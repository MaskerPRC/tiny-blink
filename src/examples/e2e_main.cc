/* tiny_e2e - framework: views under test, callbacks, pump and helpers. */

#include "e2e.h"

int g_pass = 0;
int g_fail = 0;
std::string g_current;
std::string g_data_dir;
namespace E2E {
const char* kServer = "http://127.0.0.1:8765";
}

std::vector<TestCase>& Tests() {
  static std::vector<TestCase> tests;
  return tests;
}

void Pass(const char* what) {
  ++g_pass;
}
void Fail(const char* file, int line, const std::string& what) {
  ++g_fail;
  fprintf(stderr, "  FAIL [%s] %s:%d: %s\n", g_current.c_str(), file, line,
          what.c_str());
  fflush(stderr);
}

namespace E2E {
std::vector<View*>& AllViews() {
  static std::vector<View*> views;
  return views;
}
}  // namespace E2E

/* ------------------------------------------------------------ callbacks */

static void OnLoading(void* u, int state, int progress) {
  View* v = static_cast<View*>(u);
  v->load_state = state;
  v->progress = progress;
  if (state == TINY_LOAD_LOADING) v->got_loading = true;
  if (state == TINY_LOAD_DONE) v->got_done = true;
}
static void OnTitle(void* u, const char* t) {
  static_cast<View*>(u)->title = t ? t : "";
}
static void OnUrl(void* u, const char* url) {
  static_cast<View*>(u)->url = url ? url : "";
}
static void OnCursor(void* u, int id) {
  static_cast<View*>(u)->cursors.push_back(id);
}
static void OnConsole(void* u, int level, const char* msg, const char* source,
                      int line) {
  View* v = static_cast<View*>(u);
  ConsoleLine c;
  c.level = level;
  c.msg = msg ? msg : "";
  c.source = source ? source : "";
  c.line = line;
  v->console.push_back(c);
}
static void OnDestroying(void*) {}
static void OnTooltip(void* u, const char* text) {
  static_cast<View*>(u)->tooltip = text ? text : "";
}
static int OnContextMenu(void* u, const TinyContextMenu* menu) {
  View* v = static_cast<View*>(u);
  ++v->menu_calls;
  v->menu_link = menu->utf8_link_url ? menu->utf8_link_url : "";
  v->menu_items.assign(menu->items, menu->items + menu->item_count);
  v->menu_handled = 1;
  return 1;  /* handled: no native menu in a headless run */
}
static int OnAlert(void* u, const char* m) {
  static_cast<View*>(u)->alert_msg = m ? m : "";
  return 1;
}
static int OnConfirm(void* u, const char* m, int* r) {
  View* v = static_cast<View*>(u);
  v->confirm_msg = m ? m : "";
  *r = v->confirm_answer;
  return 1;
}
static int OnPrompt(void* u, const char* m, const char* d, char** out) {
  View* v = static_cast<View*>(u);
  v->prompt_msg = m ? m : "";
  const std::string value = v->prompt_value.empty() && d ? std::string(d) : v->prompt_value;
  *out = _strdup(value.c_str());
  return v->prompt_answer;
}
static int OnFileChooser(void* u, int multi, const char* accept, char** paths,
                         int* count) {
  View* v = static_cast<View*>(u);
  ++v->chooser_calls;
  v->chooser_multiple = multi;
  v->chooser_accept = accept ? accept : "";
  *paths = nullptr;
  *count = 0;
  if (!v->chooser_paths.empty()) {
    /* "path1\0path2\0\0" */
    std::string packed;
    int n = 0;
    const char* p = v->chooser_paths.c_str();
    while (*p) {
      packed += p;
      packed += '\0';
      ++n;
      p += strlen(p) + 1;
    }
    packed += '\0';
    *paths = static_cast<char*>(malloc(packed.size()));
    memcpy(*paths, packed.data(), packed.size());
    *count = n;
  }
  return 1;
}
static TinyWebView* OnCreateView(void* u, int w, int h) {
  View* v = static_cast<View*>(u);
  ++v->create_view_calls;
  if (v->deny_create) return nullptr;
  const int width = w > 0 ? w : 400, height = h > 0 ? h : 300;
  View* child = new View(width, height, v->scale, v);
  v->children.push_back(child);
  return child->view;
}
static void OnLoadError(void* u, const char* url, int provisional, int code,
                        const char* desc) {
  View* v = static_cast<View*>(u);
  v->error_url = url ? url : "";
  v->error_provisional = provisional;
  v->error_desc = std::string(desc ? desc : "") + " (" + ToStr(code) + ")";
}
static void OnImeCaret(void*, int, int, int) {}
static void OnClose(void* u) {
  ++static_cast<View*>(u)->close_calls;
}

View::View(int w, int h, double s, View* creator, bool create_view)
    : view(nullptr), width(w), height(h), scale(s), load_state(0), progress(0),
      got_loading(false), got_done(false), confirm_answer(1), prompt_answer(1),
      menu_calls(0), menu_handled(0), chooser_calls(0), chooser_multiple(0),
      chooser_count(0), create_view_calls(0), error_provisional(0), close_calls(0),
      parent(creator), dead(false), deny_create(false) {
  memset(&dg, 0, sizeof(dg));
  dg.struct_size = sizeof(dg);
  dg.user = this;
  dg.on_loading_state = &OnLoading;
  dg.on_title = &OnTitle;
  dg.on_url = &OnUrl;
  dg.on_cursor = &OnCursor;
  dg.on_console = &OnConsole;
  dg.on_destroying = &OnDestroying;
  dg.on_tooltip = &OnTooltip;
  dg.on_context_menu = &OnContextMenu;
  dg.on_alert = &OnAlert;
  dg.on_confirm = &OnConfirm;
  dg.on_prompt = &OnPrompt;
  dg.on_file_chooser = &OnFileChooser;
  dg.on_create_view = &OnCreateView;
  dg.on_load_error = &OnLoadError;
  dg.on_ime_caret = &OnImeCaret;
  dg.on_close = &OnClose;
  TinyWebViewConfig vc;
  memset(&vc, 0, sizeof(vc));
  vc.struct_size = sizeof(vc);
  vc.width = w;
  vc.height = h;
  vc.device_scale_factor = s;
  vc.delegate = &dg;
  view = create_view ? tinyWebViewCreate(&vc) : nullptr;
  if (create_view) AllViews().push_back(this);
}

View::~View() {
  for (size_t i = 0; i < children.size(); ++i) delete children[i];
  children.clear();
  if (view) {
    tinyWebViewDestroy(view);
    view = nullptr;
  }
  dead = true;
  std::vector<View*>& all = AllViews();
  for (size_t i = 0; i < all.size(); ++i) {
    if (all[i] == this) {
      all.erase(all.begin() + i);
      break;
    }
  }
}

namespace E2E {

void Pump(int ms) {
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    const std::vector<View*> snapshot = AllViews();
    for (size_t i = 0; i < snapshot.size(); ++i) {
      if (!snapshot[i]->dead && snapshot[i]->view)
        tinyWebViewTick(snapshot[i]->view, nullptr);
    }
    tinyWebWindowPumpOnce();
    if (GetTickCount64() - start >= static_cast<ULONGLONG>(ms)) break;
    Sleep(1);
  }
}

std::string Js(View* v, const std::string& src) {
  char* out = nullptr;
  const tiny_status st = tinyWebViewRunJS(v->view, src.c_str(), &out);
  if (st != TINY_OK) {
    const TinyError* e = nullptr;
    tinyGetLastError(&e);
    Fail("(js)", 0, "RunJS failed (" + ToStr((int)st) + "): " +
                        (e ? e->message : "?") + " in: " + src.substr(0, 120));
    return "";
  }
  std::string result = out ? out : "";
  tinyFreeString(out);
  return result;
}
std::string Js(View* v, const char* src) {
  return Js(v, std::string(src));
}
bool JsBool(View* v, const char* src) {
  return Js(v, src) == "true";
}
double JsNum(View* v, const char* src) {
  return atof(Js(v, src).c_str());
}

bool WaitJs(View* v, const char* js, int timeout_ms) {
  /* a wait expression whose truthy value is a DOM object ("a && b",
   * "frames[0].document.body") stringifies to "[object ...]", never "true",
   * and JsBool compares strings - force the predicate through a boolean */
  const std::string wrapped = std::string("(!!(") + js + "))";
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    if (JsBool(v, wrapped.c_str())) return true;
    if (GetTickCount64() - start > static_cast<ULONGLONG>(timeout_ms)) return false;
    Pump(5);
  }
}

bool Reload(View* v, int timeout_ms) {
  v->got_done = false;
  v->got_loading = false;
  v->console.clear();
  const tiny_status st = tinyWebViewReload(v->view);
  if (st != TINY_OK) {
    Fail("(reload)", 0, "tinyWebViewReload failed: " + ToStr((int)st));
    return false;
  }
  return WaitLoaded(v, timeout_ms);
}

bool WaitLoaded(View* v, int timeout_ms) {
  /* the engine's loading-state callback (DONE) belongs to the NEW document;
   * readyState alone is already 'complete' for the old one mid-navigation */
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    if (v->got_done) break;
    if (GetTickCount64() - start > static_cast<ULONGLONG>(timeout_ms)) {
      Fail("(load)", 0, "the engine never reported the load as done");
      return false;
    }
    Pump(5);
  }
  return WaitJs(v, "document.readyState==='complete'", timeout_ms);
}

bool Load(View* v, const std::string& html, const char* origin) {
  v->got_done = false;
  v->got_loading = false;
  v->console.clear();
  const tiny_status st =
      tinyWebViewLoadHTML(v->view, html.c_str(), origin ? origin : "http://e2e.local/page.html");
  if (st != TINY_OK) {
    Fail("(load)", 0, "tinyWebViewLoadHTML failed: " + ToStr((int)st));
    return false;
  }
  return WaitLoaded(v, 8000);
}

bool LoadURL(View* v, const char* url) {
  v->got_done = false;
  v->got_loading = false;
  v->console.clear();
  const tiny_status st = tinyWebViewLoadURL(v->view, url);
  if (st != TINY_OK) {
    Fail("(load)", 0, "tinyWebViewLoadURL failed: " + ToStr((int)st));
    return false;
  }
  return WaitLoaded(v, 12000);
}

void Paint(View* v) {
  v->pixels.resize(static_cast<size_t>(v->width) * v->height * 4);
  TinyPaintInfo pi;
  memset(&pi, 0, sizeof(pi));
  pi.struct_size = sizeof(pi);
  pi.buffer = &v->pixels[0];
  pi.width = v->width;
  pi.height = v->height;
  pi.stride_bytes = v->width * 4;
  tinyWebViewPaint(v->view, &pi);
}

unsigned Pixel(View* v, int css_x, int css_y) {
  const int x = static_cast<int>(css_x * v->scale);
  const int y = static_cast<int>(css_y * v->scale);
  if (x < 0 || y < 0 || x >= v->width || y >= v->height) return 0;
  const unsigned char* p = &v->pixels[(static_cast<size_t>(y) * v->width + x) * 4];
  return static_cast<unsigned>(p[3]) << 24 | static_cast<unsigned>(p[2]) << 16 |
         static_cast<unsigned>(p[1]) << 8 | p[0];
}

int NonWhite(View* v, int x, int y, int w, int h) {
  int n = 0;
  for (int yy = y; yy < y + h; ++yy)
    for (int xx = x; xx < x + w; ++xx) {
      const unsigned c = Pixel(v, xx, yy);
      if (((c >> 16) & 0xFF) < 250 || ((c >> 8) & 0xFF) < 250 || (c & 0xFF) < 250) ++n;
    }
  return n;
}

int Dark(View* v, int x, int y, int w, int h) {
  int n = 0;
  for (int yy = y; yy < y + h; ++yy)
    for (int xx = x; xx < x + w; ++xx) {
      const unsigned c = Pixel(v, xx, yy);
      if (((c >> 16) & 0xFF) < 96 && ((c >> 8) & 0xFF) < 96 && (c & 0xFF) < 96) ++n;
    }
  return n;
}

int Num(const std::string& json, const char* key) {
  const std::string needle = std::string("\"") + key + "\":";
  size_t at = json.find(needle);
  if (at == std::string::npos) return -1;
  return atoi(json.c_str() + at + needle.size());
}

std::string RectJs(const char* selector) {
  return std::string("(function(){var e=document.querySelector('") + selector +
         "');if(!e)return null;var r=e.getBoundingClientRect();" +
         "return JSON.stringify({x:r.left,y:r.top,w:r.width,h:r.height});})()";
}

void Mouse(View* v, int type, int css_x, int css_y, int button, unsigned mods) {
  tinyWebViewMouseEvent(v->view, type, static_cast<int>(css_x * v->scale),
                        static_cast<int>(css_y * v->scale), button, mods);
}
void Click(View* v, int x, int y) {
  Mouse(v, TINY_MOUSE_DOWN, x, y);
  Mouse(v, TINY_MOUSE_UP, x, y);
  Pump(30);
}
void RightClick(View* v, int x, int y) {
  Mouse(v, TINY_MOUSE_DOWN, x, y, TINY_BUTTON_RIGHT);
  Mouse(v, TINY_MOUSE_UP, x, y, TINY_BUTTON_RIGHT);
  Pump(30);
}
void Move(View* v, int x, int y) {
  Mouse(v, TINY_MOUSE_MOVE, x, y, TINY_BUTTON_NONE);
  Pump(20);
}
void Wheel(View* v, double dx, double dy, int x, int y) {
  tinyWebViewWheelEvent(v->view, dx, dy, static_cast<int>(x * v->scale),
                        static_cast<int>(y * v->scale), 0);
  Pump(120);
}
void KeyRaw(View* v, int type, unsigned vk, unsigned mods) {
  tinyWebViewKeyRawEvent(v->view, type, vk, 0, mods);
  Pump(10);
}
void Press(View* v, unsigned vk, unsigned mods) {
  KeyRaw(v, TINY_KEY_DOWN, vk, mods);
  KeyRaw(v, TINY_KEY_UP, vk, mods);
  Pump(20);
}

/* UTF-8 -> UTF-16 code units */
static std::vector<unsigned short> Utf16(const char* utf8) {
  std::vector<unsigned short> out;
  const int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
  std::vector<wchar_t> wide(len > 0 ? len : 1, 0);
  if (len > 0) MultiByteToWideChar(CP_UTF8, 0, utf8, -1, &wide[0], len);
  for (int i = 0; i + 1 < len; ++i) out.push_back(static_cast<unsigned short>(wide[i]));
  return out;
}

/* the characters a virtual key produces with the given modifiers (current
 * keyboard layout): what TranslateMessage hands to WM_CHAR (Shift+3 -> '#') */
static std::vector<unsigned short> CharForVirtualKey(unsigned vk, unsigned mods) {
  const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
  BYTE state[256] = {0};
  if (mods & TINY_MOD_SHIFT) state[VK_SHIFT] = 0x80;
  if (mods & TINY_MOD_CTRL) state[VK_CONTROL] = 0x80;
  if (mods & TINY_MOD_ALT) state[VK_MENU] = 0x80;
  std::vector<unsigned short> out;
  wchar_t buf[4] = {0};
  const int n = ToUnicodeEx(vk, scan, state, buf, 4, 0, GetKeyboardLayout(0));
  for (int i = 0; i < n; ++i) out.push_back(static_cast<unsigned short>(buf[i]));
  return out;
}

void TypeChar(View* v, const char* utf8_char, unsigned mods) {
  const std::vector<unsigned short> units = Utf16(utf8_char);
  if (units.empty()) return;
  unsigned vk = 0xE7;  /* VK_PACKET: no virtual key for this character */
  std::vector<unsigned short> typed = units;
  if (units.size() == 1 && units[0] < 128) {
    const SHORT scan = VkKeyScanW(static_cast<wchar_t>(units[0]));
    if (scan != -1) {
      vk = static_cast<unsigned>(scan & 0xFF);
      /* the modifiers the layout needs for this character (Shift for 'H' or '#') */
      if (scan & 0x100) mods |= TINY_MOD_SHIFT;
      if (scan & 0x200) mods |= TINY_MOD_CTRL;
      if (scan & 0x400) mods |= TINY_MOD_ALT;
      const std::vector<unsigned short> produced = CharForVirtualKey(vk, mods);
      if (!produced.empty()) typed = produced;
    }
  }
  tinyWebViewKeyRawEvent(v->view, TINY_KEY_DOWN, vk, 0, mods);
  for (size_t i = 0; i < typed.size(); ++i)
    tinyWebViewCharEvent(v->view, typed[i], mods);
  tinyWebViewKeyRawEvent(v->view, TINY_KEY_UP, vk, 0, mods);
  Pump(15);
}

void TypeText(View* v, const char* utf8_text) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8_text);
  while (*p) {
    int len = 1;
    if (*p >= 0xF0) len = 4;
    else if (*p >= 0xE0) len = 3;
    else if (*p >= 0xC0) len = 2;
    std::string ch(reinterpret_cast<const char*>(p), len);
    TypeChar(v, ch.c_str());
    p += len;
  }
}

void Focus(View* v, bool on) {
  tinyWebViewFocusEvent(v->view, on ? 1 : 0);
  Pump(10);
}

std::string ClipGet() {
  std::string out;
  /* another process (clipboard manager, IDE) may hold the clipboard briefly */
  for (int i = 0; i < 200 && !OpenClipboard(nullptr); ++i) Sleep(10);
  HANDLE h = GetClipboardData(CF_UNICODETEXT);
  if (h) {
    const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
    if (p) {
      const int len = WideCharToMultiByte(CP_UTF8, 0, p, -1, nullptr, 0, nullptr, nullptr);
      out.resize(len > 0 ? len - 1 : 0);
      if (len > 1) WideCharToMultiByte(CP_UTF8, 0, p, -1, &out[0], len, nullptr, nullptr);
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return out;
}

void ClipSet(const std::string& utf8) {
  const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
  HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(len) * sizeof(wchar_t));
  wchar_t* p = static_cast<wchar_t*>(GlobalLock(h));
  MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, p, len);
  GlobalUnlock(h);
  /* another process (clipboard manager, IDE) may hold the clipboard briefly */
  for (int i = 0; i < 200 && !OpenClipboard(nullptr); ++i) Sleep(10);
  EmptyClipboard();
  SetClipboardData(CF_UNICODETEXT, h);
  CloseClipboard();
}

}  // namespace E2E

/* ----------------------------------------------------------------- main */

int main(int argc, char** argv) {
  /* Sleep(1) is ~15.6ms at the default system timer resolution: the pump
   * loop could not service 5ms timers more often than that */
  timeBeginPeriod(1);
  std::vector<std::string> only;
  int remote_port = 0;
  bool remote_given = false;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--only") && i + 1 < argc) {
      const char* p = argv[++i];
      while (*p) {
        const char* comma = strchr(p, ',');
        only.push_back(std::string(p, comma ? comma - p : strlen(p)));
        p = comma ? comma + 1 : p + strlen(p);
      }
    } else if (!strcmp(argv[i], "--server") && i + 1 < argc) {
      E2E::kServer = argv[++i];
    } else if (!strcmp(argv[i], "--remote") && i + 1 < argc) {
      remote_port = atoi(argv[++i]);
      remote_given = true;
    } else if (!strcmp(argv[i], "--list")) {
      for (size_t t = 0; t < Tests().size(); ++t) printf("%s\n", Tests()[t].name);
      return 0;
    }
  }

  TinyConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(cfg);
  cfg.log_level = TINY_LOG_ERROR;
  cfg.device_scale_factor = 1.0;
  /* the suite only talks to 127.0.0.1 and file://; force "direct" so the
   * machine's system proxy cannot answer for it (a proxy resolves even
   * nonexistent hosts, and the DNS-failure test then hangs forever) */
  cfg.proxy = "";
  /* --remote N: that port; --remote 0: let the engine pick a free one */
  cfg.remote_debugging_port = remote_given ? (remote_port > 0 ? remote_port : -1) : 0;
  cfg.headless = 1;
  {
    /* cookies + localStorage persistence under a private temp directory */
    wchar_t buf[MAX_PATH + 2] = {0};
    GetTempPathW(MAX_PATH + 1, buf);
    const int len = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    g_data_dir.resize(len > 0 ? len - 1 : 0);
    if (len > 1) WideCharToMultiByte(CP_UTF8, 0, buf, -1, &g_data_dir[0], len, nullptr, nullptr);
    g_data_dir += "tiny_e2e_data";
    CreateDirectoryA(g_data_dir.c_str(), nullptr);
    std::string root = g_data_dir;
    for (size_t i = 0; i < root.size(); ++i) root[i] = root[i] == '\\' ? '/' : root[i];
    cfg.data_dir = root.c_str();
  }
  const tiny_status st = tinyInitialize(&cfg);
  if (st != TINY_OK) {
    const TinyError* e = nullptr;
    tinyGetLastError(&e);
    fprintf(stderr, "tinyInitialize failed: %s\n", e ? e->message : "?");
    return 2;
  }

  int ran = 0;
  for (size_t t = 0; t < Tests().size(); ++t) {
    if (!only.empty()) {
      bool wanted = false;
      for (size_t k = 0; k < only.size(); ++k)
        if (only[k] == Tests()[t].name) wanted = true;
      if (!wanted) continue;
    }
    g_current = Tests()[t].name;
    const int before_fail = g_fail, before_pass = g_pass;
    const ULONGLONG started = GetTickCount64();
    printf("%-28s ", Tests()[t].name);
    fflush(stdout);
    Tests()[t].fn();
    /* tests leave their views behind: drop them before the next one */
    while (!AllViews().empty()) delete AllViews()[0];
    printf("%d checks, %d failed (%ums)\n", g_pass - before_pass, g_fail - before_fail,
           (unsigned)(GetTickCount64() - started));
    fflush(stdout);
    ++ran;
  }
  g_current.clear();
  tinyShutdown();
  timeEndPeriod(1);
  printf("\nE2E %s: %d checks, %d failed, %d tests\n", g_fail ? "FAIL" : "PASS", g_pass + g_fail,
         g_fail, ran);
  fflush(stdout);
  return g_fail ? 1 : 0;
}

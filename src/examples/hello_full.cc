/* tiny M3 acceptance example (blink backend).
 *
 * Loads a real HTML page through Blink 49 + V8, runs JS, and in --selftest
 * mode verifies: JS result correctness + rendered pixels are non-uniform
 * (i.e. Blink actually painted something). Exit 0 = gate passed.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <windows.h>

#include "../tiny.h"

/* diag-only export from tiny_full.dll (unstable) */
extern "C" const char* tinyFeUrlForDiag();

static void OnLog(void* user, TinyLogLevel level, const char* msg,
                  const char* file, int line) {
  const char* tag = "DEBUG";
  if (level == TINY_LOG_INFO) tag = "INFO";
  if (level == TINY_LOG_WARN) tag = "WARN";
  if (level == TINY_LOG_ERROR) tag = "ERROR";
  fprintf(stderr, "[tiny][%s] %s (%s:%d)\n", tag, msg ? msg : "",
          file ? file : "", line);
}

static void OnLoading(void* user, int state, int progress) {
  const char* s = state == 0 ? "idle" : state == 1 ? "loading" : "done";
  fprintf(stderr, "[tiny][load] %s %d%%\n", s, progress);
}

static const char kPage[] =
    "<html><head><title>tiny-blink M3</title></head>"
    "<body style='font-family:Segoe UI;background:#202831;color:#fff'>"
    "<h1>tiny-blink M3</h1>"
    "<p>Chromium 49 Blink + V8 rendering inside tiny_full.dll</p>"
    "<div id='btn' onclick='window.hits=(window.hits||0)+1'"
    " style='position:absolute;left:50px;top:150px;width:200px;height:80px;"
    "background:#3a86ff'>click me</div>"
    "<script>console.log('warm');document.title = 'tiny-' + (6*7);</script>"
    "</body></html>";

/* captured by delegates/callbacks during the run */
static char g_title[128] = {0};
static char g_cdp_last[2048] = {0};
static int g_cdp_count = 0;

/* M6 test binding: add40(n) -> n+40. Hand-parse "[n,...]" (test-only). */
static char* OnAdd40(void* user, const char* args_json) {
  (void)user;
  const char* p = strchr(args_json, '[');
  int a = atoi(p ? p + 1 : args_json);
  char* r = (char*)malloc(16);
  _snprintf(r, 16, "%d", a + 40);
  return r;
}

static void OnTitle(void* user, const char* utf8_title) {
  (void)user;
  strncpy(g_title, utf8_title ? utf8_title : "", sizeof(g_title) - 1);
}

static void OnCdpMessage(void* user, const char* utf8_json) {
  (void)user;
  ++g_cdp_count;
  fprintf(stderr, "[cdp<] %s\n", utf8_json ? utf8_json : "(empty)");
  /* append into one buffer for assertions */
  const char* m = utf8_json ? utf8_json : "";
  size_t used = strlen(g_cdp_last);
  if (used < sizeof(g_cdp_last) - 2) {
    g_cdp_last[used] = '\n';
    strncpy(g_cdp_last + used + 1, m, sizeof(g_cdp_last) - used - 2);
  }
}

/* marker file: survive console-attach weirdness for diagnosis (written to
 * the working directory, like the other scratch files of this example) */
static void Mark(const char* what) {
  FILE* f = fopen("hello_full_trace.txt", "a");
  if (!f) return;
  fprintf(f, "%s\n", what);
  fclose(f);
}

int main(int argc, char** argv) {
  Mark("main-enter");
  bool selftest = argc > 1 && strcmp(argv[1], "--selftest") == 0;
  Mark(selftest ? "selftest" : "interactive");

  TinyConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(TinyConfig);
  cfg.log_fn = &OnLog;
  cfg.log_level = TINY_LOG_INFO;
  if (tinyInitialize(&cfg) != TINY_OK) {
    Mark("init-failed");
    return 2;
  }
  Mark("init-ok");

  TinyWebViewDelegate dg;
  memset(&dg, 0, sizeof(dg));
  dg.struct_size = sizeof(TinyWebViewDelegate);
  dg.on_loading_state = &OnLoading;
  dg.on_title = &OnTitle;

  TinyWebWindowConfig wc;
  memset(&wc, 0, sizeof(wc));
  wc.struct_size = sizeof(TinyWebWindowConfig);
  wc.x = 160;
  wc.y = 160;
  wc.width = 900;
  wc.height = 700;
  wc.utf8_title = "tiny-blink M3 (blink backend)";
  wc.delegate = &dg;
  TinyWebWindow* win = tinyWebWindowCreate(&wc);
  if (!win) {
    Mark("window-failed");
    return 3;
  }
  Mark("window-ok");
  tinyWebWindowShow(win, 1);

  TinyWebView* view = tinyWebWindowGetWebView(win);

  /* devtools must attach BEFORE navigation: M49 registers execution
   * contexts via instrumentation while the agent is listening. */
  tiny_status da = tinyWebViewDevToolsAttach(view, &OnCdpMessage, nullptr);
  tinyWebViewDevToolsDispatch(view, "{\"id\":1,\"method\":\"Runtime.enable\"}");
  tinyWebViewDevToolsDispatch(view, "{\"id\":3,\"method\":\"Page.enable\"}");
  tinyWebViewDevToolsDispatch(view, "{\"id\":4,\"method\":\"Runtime.run\"}");

  if (tinyWebViewLoadHTML(view, kPage, "http://tiny.blink/") != TINY_OK) {
    const TinyError* e = nullptr;
    tinyGetLastError(&e);
    fprintf(stderr, "LoadHTML failed: %s\n", e ? e->message : "?");
    return 4;
  }

  /* give the loader+layout a few pumps before asking JS for results */
  for (int i = 0; i < 30; ++i) {
    tinyWebWindowPumpOnce();
    Sleep(15);
  }

  char* js = nullptr;
  tiny_status st = tinyWebViewRunJS(view, "6*7", &js);
  fprintf(stderr, "RunJS(6*7) -> st=%d result=%s\n", st, js ? js : "(null)");
  bool js_ok = (st == TINY_OK) && js && strcmp(js, "42") == 0;
  tinyFreeString(js);

  /* --- M3 input E2E: click the button, expect window.hits==1 ---
   * mouse coordinates are device pixels: #btn sits at CSS (50,150) 200x80, so
   * scale the probe point by the view's device scale (system DPI here) */
  for (int i = 0; i < 10; ++i) {
    tinyWebWindowPumpOnce();
    Sleep(15);
  }
  const double scale = tinyWebViewGetDeviceScaleFactor(view);
  const int click_x = static_cast<int>(100 * scale);
  const int click_y = static_cast<int>(180 * scale);
  tiny_status m1 = tinyWebViewMouseEvent(view, TINY_MOUSE_DOWN, click_x, click_y,
                                         TINY_BUTTON_LEFT, 0);
  tiny_status m2 = tinyWebViewMouseEvent(view, TINY_MOUSE_UP, click_x, click_y,
                                         TINY_BUTTON_LEFT, 0);
  for (int i = 0; i < 10; ++i) {
    tinyWebWindowPumpOnce();
    Sleep(15);
  }
  char* hits = nullptr;
  tinyWebViewRunJS(view, "window.hits||0", &hits);
  bool click_ok = (m1 == TINY_OK) && (m2 == TINY_OK) && hits &&
                  strcmp(hits, "1") == 0;
  fprintf(stderr, "click E2E -> hits=%s (expect 1) ok=%d\n", hits ? hits : "?",
          (int)click_ok);
  tinyFreeString(hits);

  /* --- title callback --- */
  bool title_ok = strcmp(g_title, "tiny-42") == 0;
  fprintf(stderr, "title cb -> '%s' (expect 'tiny-42') ok=%d\n", g_title,
          (int)title_ok);

  /* --- M4 CDP roundtrip: contexts were registered during load --- */
  for (int i = 0; i < 10; ++i) {
    tinyWebWindowPumpOnce();
    Sleep(15);
  }
  g_cdp_count = 0;
  g_cdp_last[0] = 0;
  tinyWebViewDevToolsDispatch(
      view,
      "{\"id\":2,\"method\":\"Runtime.evaluate\","
      "\"params\":{\"expression\":\"5*8\",\"returnByValue\":true,"
      "\"contextId\":1}}");
  for (int i = 0; i < 20 && strstr(g_cdp_last, "\"id\":2") == nullptr; ++i) {
    tinyWebWindowPumpOnce();
    Sleep(15);
  }
  bool cdp_ok = da == TINY_OK && strstr(g_cdp_last, "\"id\":2") &&
                strstr(g_cdp_last, "40");
  fprintf(stderr, "CDP roundtrip -> %d msgs, got: %.220s ok=%d\n", g_cdp_count,
          g_cdp_last[0] ? g_cdp_last : "(none)", (int)cdp_ok);
  tinyWebViewDevToolsDetach(view);

  /* --- M6: bind AFTER load (post-hoc injection into live context) --- */
  tiny_status ba = tinyWebViewBindFunction(view, "add40", &OnAdd40, nullptr);
  char* chk = nullptr;
  tiny_status cs2 = tinyWebViewRunJS(view, "add40(2)", &chk);
  bool bind_ok = (ba == TINY_OK) && (cs2 == TINY_OK) && chk &&
                 strcmp(chk, "42") == 0;
  fprintf(stderr, "bind add40(2) -> st=%d result=%s ok=%d\n", cs2,
          chk ? chk : "?", (int)bind_ok);
  tinyFreeString(chk);

  /* --- M5a: file:// load through our URL loader --- */
  FILE* mf = fopen("mini.html", "wb");
  if (mf) {
    fputs("<html><body style='background:#fff'><div id='m'>77</div>"
          "</body></html>", mf);
    fclose(mf);
  }
  /* the page sits in the working directory: build its file:// URL from there
   * (backslashes are not URL separators) */
  std::string dir;
  {
    char cwd[MAX_PATH] = {0};
    if (GetCurrentDirectoryA(MAX_PATH, cwd)) dir = cwd;
  }
  for (size_t i = 0; i < dir.size(); ++i)
    if (dir[i] == '\\') dir[i] = '/';
  tiny_status fu = tinyWebViewLoadURL(view, ("file:///" + dir + "/mini.html").c_str());
  for (int i = 0; i < 30; ++i) {
    tinyWebWindowPumpOnce();
    Sleep(15);
  }
  char* mv = nullptr;
  tinyWebViewRunJS(view, "document.getElementById('m')?"
                         "document.getElementById('m').textContent:'none'",
                   &mv);
  bool file_ok = (fu == TINY_OK) && mv && strcmp(mv, "77") == 0;
  fprintf(stderr, "file:// load -> %s ok=%d\n", mv ? mv : "?", (int)file_ok);
  tinyFreeString(mv);

  /* --- M4b: devtools window rendered by our own kernel --- */
  tiny_status od = tinyWebViewOpenDevTools(view, TINY_DEVTOOLS_WINDOW);
  /* frontend loads ~250 resources; each link needs a pump drain. Drive the
   * shared engine pump directly instead of waiting for 15ms WM_TIMERs. */
  for (int i = 0; i < 3000; ++i) {
    tinyWebWindowPumpOnce();
    tinyWebViewTick(view, nullptr);  /* drains the engine task pump */
    Sleep(1);
  }
  long long emb = 0, bmsgs = 0, fest = 0, diag = -1;
  tinyGetStat(1, &emb);
  tinyGetStat(2, &bmsgs);
  tinyGetStat(3, &fest);
  tinyGetStat(4, &diag);  /* probes frontend JS world, result in title */
  fprintf(stderr,
          "devtools window -> st=%d fe_state=%lld backend_msgs=%lld "
          "embedder_msgs=%lld\n",
          od, fest, bmsgs, emb);
  {
    const char* probe = tinyFeUrlForDiag();
    fprintf(stderr, "frontend probe -> %s\n", probe ? probe : "(none)");
  }
  bool dt_ok = (od == TINY_OK) && emb > 0;
  fprintf(stderr, "devtools ok=%d\n", (int)dt_ok);

  /* --- M5b: real network through WinHTTP (python http.server on 8765) --- */
  tiny_status nu = tinyWebViewLoadURL(view, "http://127.0.0.1:8765/mini.html");
  for (int i = 0; i < 80; ++i) {
    tinyWebWindowPumpOnce();
    Sleep(15);
  }
  char* nv = nullptr;
  tinyWebViewRunJS(view,
                   "document.getElementById('m')?"
                   "document.getElementById('m').textContent:'none'",
                   &nv);
  bool net_ok = (nu == TINY_OK) && nv && strcmp(nv, "77") == 0;
  fprintf(stderr, "net(WinHTTP) -> %s ok=%d\n", nv ? nv : "?", (int)net_ok);
  tinyFreeString(nv);

  if (selftest) {
    /* pixel check: paint into our own buffer, count distinct colors */
    const int W = 900, H = 700;
    unsigned char* buf = new unsigned char[(size_t)W * H * 4];
    TinyPaintInfo pi;
    memset(&pi, 0, sizeof(pi));
    pi.struct_size = sizeof(TinyPaintInfo);
    pi.buffer = buf;
    pi.width = W;
    pi.height = H;
    pi.stride_bytes = W * 4;
    tiny_status pst = tinyWebViewPaint(view, &pi);
    unsigned first = *(unsigned*)buf;
    bool uniform = true;
    for (int i = 4; i < W * H * 4; i += 4) {
      if (*(unsigned*)(buf + i) != first) {
        uniform = false;
        break;
      }
    }
    delete[] buf;
    tinyWebWindowDestroy(win);
    tinyShutdown();
    fprintf(stderr,
            "SELFTEST paint:%d uniform:%d js:%d click:%d title:%d cdp:%d "
            "bind:%d file:%d devtools:%d net:%d\n",
            pst == TINY_OK, (int)uniform, (int)js_ok, (int)click_ok,
            (int)title_ok, (int)cdp_ok, (int)bind_ok, (int)file_ok,
            (int)dt_ok, (int)net_ok);
    bool pass = (pst == TINY_OK) && !uniform && js_ok && click_ok && title_ok &&
                cdp_ok && bind_ok && file_ok && dt_ok && net_ok;
    fprintf(stderr, pass ? "SELFTEST PASS (render+v8+input+title+cdp)\n"
                         : "SELFTEST FAIL\n");
    return pass ? 0 : 9;
  }

  tinyWebWindowRunMessageLoop();
  tinyWebWindowDestroy(win);
  tinyShutdown();
  return 0;
}

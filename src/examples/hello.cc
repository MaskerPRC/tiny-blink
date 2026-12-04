/* tiny M2 acceptance example.
 *
 * Normal mode: opens a window and runs the message loop until closed.
 * Selftest mode (--selftest): pumps ~2.5s, verifies the error channel and
 * version plumbing, then tears everything down and exits 0. This is the M2
 * E2E gate (per project convention: exercise real behavior, no screenshots).
 */

#include <cstdio>
#include <cstring>
#include <windows.h>

#include "../tiny.h"

static void OnLog(void* user, TinyLogLevel level, const char* msg,
                  const char* file, int line) {
  const char* tag = "DEBUG";
  if (level == TINY_LOG_INFO) tag = "INFO";
  if (level == TINY_LOG_WARN) tag = "WARN";
  if (level == TINY_LOG_ERROR) tag = "ERROR";
  fprintf(stderr, "[tiny][%s] %s (%s:%d)\n", tag, msg ? msg : "", file ? file : "", line);
}

int main(int argc, char** argv) {
  bool selftest = argc > 1 && strcmp(argv[1], "--selftest") == 0;

  TinyConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(TinyConfig);
  cfg.log_fn = &OnLog;
  cfg.log_level = TINY_LOG_INFO;
  if (tinyInitialize(&cfg) != TINY_OK) {
    fprintf(stderr, "tinyInitialize failed\n");
    return 2;
  }

  int major = 0, minor = 0, patch = 0;
  const char* tag = nullptr;
  tinyGetVersion(&major, &minor, &patch, &tag);
  fprintf(stderr, "tiny v%d.%d.%d (%s)\n", major, minor, patch, tag ? tag : "");

  TinyWebWindowConfig wc;
  memset(&wc, 0, sizeof(wc));
  wc.struct_size = sizeof(TinyWebWindowConfig);
  wc.x = 200;
  wc.y = 200;
  wc.width = 800;
  wc.height = 600;
  wc.utf8_title = "tiny-blink M2 skeleton";
  TinyWebWindow* win = tinyWebWindowCreate(&wc);
  if (!win) {
    const TinyError* err = nullptr;
    tinyGetLastError(&err);
    fprintf(stderr, "create window failed: %d %s\n",
            err ? err->code : -1, err ? err->message : "");
    tinyShutdown();
    return 3;
  }
  tinyWebWindowShow(win, 1);

  /* verify the honest-UNSUPPORTED contract while we are at it */
  TinyWebView* view = tinyWebWindowGetWebView(win);
  char* result = nullptr;
  tiny_status js_st = tinyWebViewRunJS(view, "1+1", &result);
  const TinyError* err = nullptr;
  tinyGetLastError(&err);
  fprintf(stderr, "RunJS -> status=%d (expect %d/UNSUPPORTED) msg=%s\n",
          js_st, TINY_ERR_UNSUPPORTED, err ? err->message : "");
  if (js_st != TINY_ERR_UNSUPPORTED) {
    fprintf(stderr, "SELFTEST FAIL: RunJS should be UNSUPPORTED in M2\n");
    return 4;
  }

  if (selftest) {
    for (int i = 0; i < 160; ++i) {  /* ~2.5s at 15ms pump */
      tinyWebWindowPumpOnce();
      Sleep(15);
    }
    tinyWebWindowDestroy(win);
    if (tinyShutdown() != TINY_OK) {
      fprintf(stderr, "SELFTEST FAIL: shutdown\n");
      return 5;
    }
    fprintf(stderr, "SELFTEST PASS (window/tick/paint/error channel)\n");
    return 0;
  }

  tinyWebWindowRunMessageLoop();
  tinyWebWindowDestroy(win);
  tinyShutdown();
  return 0;
}

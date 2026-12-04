/* tiny_probe - headless driver for the engine (no window, no screenshot).

 * Loads a document, pumps the engine for a while, then runs scripts and
 * prints their results. Every experiment during engine work goes through
 * here: "what does the DOM actually compute" without rebuilding anything.
 *
 *   tiny_probe --file page.html [--wait 800] --eval "expr" [--eval "expr2"]
 *   tiny_probe --url file:///x/y.html --eval "document.readyState"
 *   tiny_probe --file p.html --cdp '{"id":1,"method":"Runtime.evaluate",'
 *                                  '"params":{"expression":"1+1"}}'
 *   tiny_probe --file p.html --cdpfile cmds.txt   # one CDP message per line
 *
 * Output goes to stderr (the process hosts two CRTs; stdout is unreliable).
 */

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <windows.h>

#include "tiny.h"

static void OnLog(void*, TinyLogLevel lv, const char* msg, const char* file,
                  int line) {
  if (lv < TINY_LOG_WARN) return;
  const char* tag = lv == TINY_LOG_ERROR ? "ERROR" : "WARN";
  fprintf(stderr, "[tiny][%s] %s (%s:%d)\n", tag, msg ? msg : "",
          file ? file : "", line);
}

/* ---- CDP: raw protocol messages in, responses out ---- */
static std::vector<std::string> g_cdp_msgs;
static void OnCdpMessage(void*, const char* json) {
  g_cdp_msgs.push_back(json ? json : "");
}
static int JsonIntField(const std::string& json, const char* field) {
  const std::string key = std::string("\"") + field + "\":";
  const size_t at = json.find(key);
  return at == std::string::npos ? -1 : atoi(json.c_str() + at + key.size());
}
static std::string JsonStrField(const std::string& json, const char* field) {
  const std::string key = std::string("\"") + field + "\":";
  const size_t at = json.find(key);
  if (at == std::string::npos) return "";
  const size_t start = at + key.size() + 1;
  const size_t end = json.find('"', start);
  return json.substr(start, end == std::string::npos ? std::string::npos : end - start);
}
static void PumpFor(TinyWebView* view, int ms) {
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    TinyTickReport rep;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = sizeof(TinyTickReport);
    tinyWebViewTick(view, &rep);
    if (GetTickCount64() - start >= (ULONGLONG)ms) break;
    Sleep(2);
  }
}

static std::string Slurp(const char* path) {
  FILE* f = fopen(path, "rb");
  if (!f) return std::string();
  std::string data;
  char buf[8192];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
  fclose(f);
  return data;
}

int main(int argc, char** argv) {
  std::string url, file;
  int wait_ms = 800;
  int width = 1000, height = 560;
  double scale = 0;  /* device scale factor; 0 = system DPI */
  std::string evals[16];
  int nevals = 0;
  std::vector<std::string> cdp;  /* raw messages, answered in order */

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--url") && i + 1 < argc) url = argv[++i];
    else if (!strcmp(argv[i], "--file") && i + 1 < argc) file = argv[++i];
    else if (!strcmp(argv[i], "--wait") && i + 1 < argc) wait_ms = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = atof(argv[++i]);
    else if (!strcmp(argv[i], "--size") && i + 2 < argc) {
      width = atoi(argv[++i]);
      height = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--eval") && i + 1 < argc && nevals < 16) {
      evals[nevals++] = argv[++i];
    }
    else if (!strcmp(argv[i], "--cdp") && i + 1 < argc) {
      cdp.push_back(argv[++i]);
    }
    else if (!strcmp(argv[i], "--cdpfile") && i + 1 < argc) {
      /* one message per line; lines starting with # are comments */
      const std::string all = Slurp(argv[++i]);
      size_t pos = 0;
      while (pos < all.size()) {
        size_t eol = all.find('\n', pos);
        std::string line = all.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? all.size() : eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line[0] != '#') cdp.push_back(line);
      }
    }
  }
  if (url.empty() && file.empty()) {
    fprintf(stderr, "usage: tiny_probe (--url u | --file f) [--wait ms] "
                    "[--size w h] [--eval js]...\n");
    return 1;
  }

  TinyConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(TinyConfig);
  cfg.log_fn = &OnLog;
  cfg.log_level = TINY_LOG_WARN;
  cfg.device_scale_factor = scale;
  {
    tiny_status st = tinyInitialize(&cfg);
    if (st != TINY_OK) {
      const TinyError* e = nullptr;
      tinyGetLastError(&e);
      fprintf(stderr, "[probe] tinyInitialize failed: %d %s\n", (int)st, e ? e->message : "?");
      return 2;
    }
  }

  TinyWebViewConfig vc;
  memset(&vc, 0, sizeof(vc));
  vc.struct_size = sizeof(TinyWebViewConfig);
  vc.width = width;
  vc.height = height;
  TinyWebView* view = tinyWebViewCreate(&vc);
  if (!view) return 3;

  /* attach before the navigation: the agent must see the page from the start */
  if (!cdp.empty()) tinyWebViewDevToolsAttach(view, &OnCdpMessage, nullptr);

  tiny_status st;
  if (!file.empty()) {
    std::string html = Slurp(file.c_str());
    std::string base = "file:///" + file;
    for (size_t i = 0; i < base.size(); ++i)
      if (base[i] == '\\') base[i] = '/';
    st = tinyWebViewLoadHTML(view, html.c_str(), base.c_str());
  } else {
    st = tinyWebViewLoadURL(view, url.c_str());
  }
  if (st != TINY_OK) {
    const TinyError* e = nullptr;
    tinyGetLastError(&e);
    fprintf(stderr, "[probe] load failed: %s\n", e ? e->message : "?");
    return 4;
  }

  /* pump: the engine is host-ticked, so "time passing" is our loop */
  ULONGLONG t0 = GetTickCount64();
  ULONGLONG last = t0;
  while (GetTickCount64() - t0 < (ULONGLONG)wait_ms) {
    TinyTickReport rep;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = sizeof(TinyTickReport);
    tinyWebViewTick(view, &rep);
    Sleep(2);
    if (GetTickCount64() - last > 250) {  /* progress heartbeat */
      last = GetTickCount64();
      fprintf(stderr, "[probe] loading_state=%d\n", rep.loading_state);
    }
  }

  for (int i = 0; i < nevals; ++i) {
    char* out = nullptr;
    fprintf(stderr, "[probe] eval %d start\n", i);
    fflush(stderr);
    tiny_status es = tinyWebViewRunJS(view, evals[i].c_str(), &out);
    fprintf(stderr, "EVAL[%d] st=%d\n%s\n", i, (int)es, out ? out : "(null)");
    fflush(stderr);
    tinyFreeString(out);
  }

  for (size_t i = 0; i < cdp.size(); ++i) {
    const int id = JsonIntField(cdp[i], "id");
    const size_t before = g_cdp_msgs.size();
    const std::string key = "\"id\":" + std::to_string((long long)id);
    tinyWebViewDevToolsDispatch(view, cdp[i].c_str());
    const ULONGLONG start = GetTickCount64();
    size_t found = (size_t)-1;
    while (found == (size_t)-1) {
      for (size_t m = before; m < g_cdp_msgs.size(); ++m) {
        if (g_cdp_msgs[m].find(key) != std::string::npos) {
          found = m;
          break;
        }
      }
      if (found != (size_t)-1) break;
      if (GetTickCount64() - start > 8000) break;
      PumpFor(view, 5);
    }
    fprintf(stderr, "CDP[%s] %s\n", JsonStrField(cdp[i], "method").c_str(),
            found == (size_t)-1 ? "(no response)" : g_cdp_msgs[found].c_str());
    fflush(stderr);
  }
  if (!cdp.empty()) {
    /* everything else the backend pushed (events, state updates) */
    for (size_t m = 0; m < g_cdp_msgs.size(); ++m) {
      const std::string& j = g_cdp_msgs[m];
      if (j.find("\"method\":") != std::string::npos) {
        fprintf(stderr, "EVENT %s\n", j.c_str());
      } else if (j.size() < 400) {
        fprintf(stderr, "RAW[%u] %s\n", (unsigned)m, j.c_str());
      } else {
        fprintf(stderr, "RAW[%u] (%u bytes) %s...\n", (unsigned)m, (unsigned)j.size(),
                j.substr(0, 120).c_str());
      }
    }
  }

  if (!cdp.empty()) tinyWebViewDevToolsDetach(view);
  tinyWebViewDestroy(view);
  tinyShutdown();
  fprintf(stderr, "[probe] done\n");
  return 0;
}

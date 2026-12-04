/* demo: baidu-search —— 用 tiny 内核渲染一个简版百度搜索页
 *
 * 用法:
 *   demo_baidu.exe                交互模式（窗口，输入框可打字，按钮可点）
 *   demo_baidu.exe --shot out.bmp 渲染 1.5s 后截帧存 BMP 再退出（无头验证）
 *
 * HTML 与本文件同目录（baidu.html），经 file:// 由 tiny 的加载器读取。
 */

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <windows.h>

#include "tiny.h"

static void OnLog(void*, TinyLogLevel lv, const char* msg, const char* file,
                  int line) {
  const char* tag = lv == TINY_LOG_ERROR ? "ERROR" : lv == TINY_LOG_WARN ? "WARN" : "INFO";
  fprintf(stderr, "[tiny][%s] %s (%s:%d)\n", tag, msg ? msg : "", file ? file : "", line);
}

static void OnTitle(void*, const char* t) {
  fprintf(stderr, "[demo] title -> %s\n", t);
}

/* 把 BGRA 顶到下的帧写成 24 位 BMP（行序反转） */
static bool SaveBmp(const char* path, const unsigned char* bgra, int w, int h) {
  FILE* f = fopen(path, "wb");
  if (!f) return false;
  int row = ((w * 3 + 3) / 4) * 4;
  unsigned char hdr[54];
  unsigned int fsz = 54 + (unsigned)row * h;
  memset(hdr, 0, sizeof(hdr));
  memcpy(hdr, "BM", 2);
  memcpy(hdr + 2, &fsz, 4);
  hdr[10] = 54;                       /* pixel data offset */
  hdr[14] = 40;                       /* BITMAPINFOHEADER */
  *(int*)(hdr + 18) = w;
  *(int*)(hdr + 22) = h;
  *(short*)(hdr + 26) = 1;
  *(short*)(hdr + 28) = 24;
  fwrite(hdr, 1, 54, f);
  std::string pad(row - w * 3, '\0');
  for (int y = h - 1; y >= 0; --y) {
    for (int x = 0; x < w; ++x) {
      unsigned char px[3] = {bgra[(y * w + x) * 4 + 0],
                             bgra[(y * w + x) * 4 + 1],
                             bgra[(y * w + x) * 4 + 2]};
      fwrite(px, 1, 3, f);
    }
    if (row > w * 3) fwrite(pad.data(), 1, pad.size(), f);
  }
  fclose(f);
  return true;
}

int main(int argc, char** argv) {
  const char* shot = nullptr;
  bool devtools = false;
  bool dump = false;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
    else if (!strcmp(argv[i], "--devtools")) devtools = true;
    else if (!strcmp(argv[i], "--dump")) dump = true;
  }

  /* 定位 baidu.html：exe 所在目录 */
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  wchar_t* slash = wcsrchr(exe, L'\\');
  if (slash) *slash = 0;
  char dir[MAX_PATH * 3];
  WideCharToMultiByte(CP_UTF8, 0, exe, -1, dir, sizeof(dir), 0, 0);
  std::string url = "file:///" + std::string(dir) + "/baidu.html";
  for (size_t i = 0; i < url.size(); ++i)
    if (url[i] == '\\') url[i] = '/';

  TinyConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(TinyConfig);
  cfg.log_fn = &OnLog;
  cfg.log_level = TINY_LOG_INFO;
  if (tinyInitialize(&cfg) != TINY_OK) return 2;

  TinyWebViewDelegate dg;
  memset(&dg, 0, sizeof(dg));
  dg.struct_size = sizeof(TinyWebViewDelegate);
  dg.on_title = &OnTitle;

  TinyWebWindowConfig wc;
  memset(&wc, 0, sizeof(wc));
  wc.struct_size = sizeof(TinyWebWindowConfig);
  wc.x = 160;
  wc.y = 120;
  wc.width = 1000;
  wc.height = 560;
  wc.size_is_logical = 1;  /* 1000x560 CSS px on any DPI */
  wc.utf8_title = u8"百度一下，你就知道";
  wc.delegate = &dg;
  TinyWebWindow* win = tinyWebWindowCreate(&wc);
  if (!win) return 3;
  tinyWebWindowShow(win, 1);

  TinyWebView* view = tinyWebWindowGetWebView(win);
  if (tinyWebViewLoadURL(view, url.c_str()) != TINY_OK) {
    const TinyError* e = nullptr;
    tinyGetLastError(&e);
    fprintf(stderr, "[demo] load failed: %s\n", e ? e->message : "?");
    return 4;
  }

  if (dump) {
    /* DOM 渲染尺寸探针：逐元素输出实际 rect + 计算样式，再对关键几何做断言。
     * stderr：本进程双 CRT，重定向到文件时是带缓冲的，所以每次打印后 fflush。 */
    for (int i = 0; i < 80; ++i) {
      tinyWebWindowPumpOnce();
      Sleep(10);
    }
    static const char kDomDumpJs[] =
        "(function(){var out=[];"
        "function r(el){var b=el.getBoundingClientRect();"
        "return [Math.round(b.left),Math.round(b.top),Math.round(b.width),"
        "Math.round(b.height)].join(',');}"
        "out.push('VW dpr='+window.devicePixelRatio+' inner='+innerWidth+'x'+innerHeight"
        "+' docEl='+document.documentElement.clientWidth+'x'+document.documentElement.clientHeight"
        "+' scroll='+document.documentElement.scrollWidth+'x'+document.documentElement.scrollHeight"
        "+' compat='+document.compatMode);"
        "out.push('UA '+navigator.userAgent+' lang='+navigator.language"
        "+' charset='+document.characterSet+' fonts='+(document.fonts?document.fonts.status:'none'));"
        "var all=document.querySelectorAll('html,body,body *');"
        "for(var i=0;i<all.length;i++){var el=all[i];var cs=getComputedStyle(el);"
        "var t=el.children.length===0?(el.value!==undefined&&el.tagName==='INPUT'?el.value:"
        "(el.textContent||'')):'';t=String(t).replace(/\\s+/g,' ').trim().slice(0,24);"
        "out.push(el.tagName.toLowerCase()+(el.id?'#'+el.id:'')"
        "+(typeof el.className==='string'&&el.className?'.'+el.className.trim().split(/\\s+/).join('.'):'')"
        "+' rect='+r(el)+' fs='+cs.fontSize+' lh='+cs.lineHeight+' fw='+cs.fontWeight"
        "+' ff='+cs.fontFamily.split(',')[0]+' color='+cs.color+' bg='+cs.backgroundColor"
        "+' vis='+cs.visibility+' disp='+cs.display+' ovf='+cs.overflow+' t=\"'+t+'\"');}"
        "return out.join('\\n');})()";
    char* out = nullptr;
    tiny_status ds = tinyWebViewRunJS(view, kDomDumpJs, &out);
    fprintf(stderr, "DUMP st=%d\n%s\n", ds, out ? out : "(null)");
    fflush(stderr);

    /* 布局/样式回归断言：label=value 一行一条，与下表逐条比对。
     * 期望值 = Chromium 49 的标准结果（block 流 + float + 绝对定位 + UA 样式表
     * + 默认字号 16px）。UA 默认值用隐藏容器里的新建元素探测；脱离文档的元素
     * getComputedStyle 一律返回空串（Chromium 就这样）。 */
    static const char kChecksJs[] =
        "(function(){var o=[];"
        "var host=document.createElement('div');host.style.display='none';document.body.appendChild(host);"
        "function b(sel,i){return document.querySelectorAll(sel)[i||0].getBoundingClientRect();}"
        "function p(l,r){o.push(l+'.x='+Math.round(r.left));o.push(l+'.y='+Math.round(r.top));"
        "o.push(l+'.w='+Math.round(r.width));o.push(l+'.h='+Math.round(r.height));}"
        "function mk(t){var e=document.createElement(t);host.appendChild(e);return getComputedStyle(e);}"
        "function st(k,v){var e=document.createElement('p');host.appendChild(e);e.style[k]=v;return getComputedStyle(e);}"
        "function q(s,k){return getComputedStyle(document.querySelector(s))[k];}"
        "p('html',b('html'));p('nav',b('.top-nav'));p('navlink',b('.top-nav a'));"
        "p('center',b('.center'));p('logo',b('.logo'));p('b1',b('.b1'));p('b2',b('.b2'));"
        "p('b3',b('.b3'));p('kw',b('#kw'));p('go',b('#go'));p('hot',b('.hot-links'));"
        "p('hot1',b('.hot-links a'));p('hot5',b('.hot-links a',4));p('qr',b('.qr-card'));"
        "p('qrbox',b('.qr-box'));p('footer',b('.footer'));"
        "o.push('html.fs='+q('html','fontSize'));o.push('body.disp='+q('body','display'));"
        "o.push('nav.fs='+q('.top-nav','fontSize'));o.push('nav.align='+q('.top-nav','textAlign'));"
        "o.push('nav.padL='+q('.top-nav','paddingLeft'));o.push('logo.fs='+q('.logo','fontSize'));"
        "o.push('logo.fw='+q('.logo','fontWeight'));o.push('logo.center.x='+Math.round((b('.b1').left+b('.b3').right)/2));"
        "o.push('kw.borderL='+q('#kw','borderLeftWidth'));o.push('kw.padL='+q('#kw','paddingLeft'));"
        "o.push('go.radiusR='+q('#go','borderTopRightRadius'));o.push('hot.ovf='+q('.hot-links','overflow'));"
        "o.push('qr.pos='+q('.qr-card','position'));o.push('hotcolor='+q('.hot-links .hot','color'));"
        "o.push('script.disp='+mk('script').display);o.push('div.disp='+mk('div').display);"
        "o.push('span.disp='+mk('span').display);o.push('h1.fs='+mk('h1').fontSize);"
        "o.push('b.fw='+mk('b').fontWeight);o.push('ul.list='+mk('ul').listStyleType);"
        "o.push('input.disp='+mk('input').display);"
        "o.push('serif.ff='+st('fontFamily','serif').fontFamily);"
        "o.push('medium='+st('fontSize','medium').fontSize);"
        "o.push('em='+st('fontSize','1.5em').fontSize);"
        "o.push('small='+st('fontSize','small').fontSize);"
        "o.push('lang='+navigator.language);o.push('charset='+document.characterSet);"
        "return o.join('\\n');})()";
    char* got = nullptr;
    tiny_status cs = tinyWebViewRunJS(view, kChecksJs, &got);
    static const char* kExpected[] = {
        "html.x=0", "html.y=0", "html.w=1000", "html.h=349",
        "nav.x=0", "nav.y=0", "nav.w=1000", "nav.h=40",
        "navlink.x=720", "navlink.w=26", "navlink.h=17",
        "center.x=0", "center.y=136", "center.w=1000",
        "logo.x=0", "logo.y=136", "logo.w=1000", "logo.h=75",
        "b1.x=380", "b1.y=136", "b1.w=60", "b2.x=440", "b2.w=60", "b3.x=500", "b3.w=120",
        "kw.x=220", "kw.y=239", "kw.w=448", "kw.h=40",
        "go.x=668", "go.y=239", "go.w=108", "go.h=40",
        "hot.x=220", "hot.y=297", "hot.w=560", "hot.h=52",
        "hot1.x=220", "hot1.y=297", "hot1.w=130", "hot1.h=26",
        "hot5.x=220", "hot5.y=323", "hot5.w=130",
        "qr.x=768", "qr.y=120", "qr.w=168", "qrbox.x=791", "qrbox.y=120",
        "qrbox.w=122", "qrbox.h=122", "qr.h=146",
        "footer.x=0", "footer.y=496", "footer.w=1000", "footer.h=32",
        "html.fs=16px", "body.disp=block", "nav.fs=13px", "nav.align=right",
        "nav.padL=24px", "logo.fs=56px", "logo.fw=bold", "logo.center.x=500",
        "kw.borderL=2px", "kw.padL=12px", "go.radiusR=10px", "hot.ovf=hidden",
        "qr.pos=absolute", "hotcolor=rgb(242, 109, 95)",
        "script.disp=none", "div.disp=block", "span.disp=inline", "h1.fs=32px",
        "b.fw=bold", "ul.list=disc", "input.disp=inline-block", "serif.ff=serif",
        "medium=16px", "em=24px", "small=13px",
    };
    int fails = 0, checks = 0;
    std::string got_text = got ? got : "";
    std::map<std::string, std::string> kv;
    size_t pos = 0;
    while (pos < got_text.size()) {
      size_t eol = got_text.find('\n', pos);
      if (eol == std::string::npos) eol = got_text.size();
      std::string line = got_text.substr(pos, eol - pos);
      pos = eol + 1;
      size_t eq = line.find('=');
      if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    for (size_t i = 0; i < sizeof(kExpected) / sizeof(kExpected[0]); ++i) {
      std::string exp = kExpected[i];
      size_t eq = exp.find('=');
      std::string key = exp.substr(0, eq);
      std::map<std::string, std::string>::const_iterator it = kv.find(key);
      ++checks;
      if (it != kv.end() && it->second == exp.substr(eq + 1)) continue;
      ++fails;
      fprintf(stderr, "  FAIL %s  (got %s)\n", kExpected[i],
              it == kv.end() ? "<missing>" : it->second.c_str());
    }
    fprintf(stderr, "LAYOUT %s: %d checks, %d failed (dump st=%d checks st=%d)\n",
            fails ? "FAIL" : "PASS", checks, fails, (int)ds, (int)cs);
    fflush(stderr);
    tinyFreeString(out);
    tinyFreeString(got);
    tinyWebWindowDestroy(win);
    tinyShutdown();
    return fails ? 9 : 0;
  }

  if (devtools) {
    /* DevTools 窗口 —— 由 tiny 自己的内核渲染（M49 前端 + 原生桥） */
    tiny_status od = tinyWebViewOpenDevTools(view, TINY_DEVTOOLS_WINDOW);
    fprintf(stderr, "[demo] devtools -> %d\n", od);
    for (int i = 0; i < 2500; ++i) {  /* 前端加载需要持续泵 */
      tinyWebWindowPumpOnce();
      tinyWebViewTick(view, nullptr);
      Sleep(2);
    }
  }

  if (shot) {
    /* 无头模式：渲染稳定后截帧验证（像素多样性 + 链接蓝色出现） */
    for (int i = 0; i < 140; ++i) {
      tinyWebWindowPumpOnce();
      Sleep(10);
    }
    const double S = tinyWebViewGetDeviceScaleFactor(view);
    const int W = (int)(1000 * S + 0.5), H = (int)(560 * S + 0.5);
    unsigned char* buf = new unsigned char[(size_t)W * H * 4];
    TinyPaintInfo pi;
    memset(&pi, 0, sizeof(pi));
    pi.struct_size = sizeof(TinyPaintInfo);
    pi.buffer = buf;
    pi.width = W;
    pi.height = H;
    pi.stride_bytes = W * 4;
    tiny_status st = tinyWebViewPaint(view, &pi);
    SaveBmp(shot, buf, W, H);

    /* 自动断言：页面确实画了东西 */
    unsigned first = *(unsigned*)buf;
    int distinct = 0, blue_px = 0;
    for (int i = 4; i < W * H * 4; i += 4) {
      unsigned v = *(unsigned*)(buf + i);
      if (v != first) ++distinct;
      /* #4e6ef2 -> BGRA: (f2,6e,4e) */
      int b = buf[i], g = buf[i + 1], r = buf[i + 2];
      if (r > 40 && r < 110 && g > 80 && g < 140 && b > 200) ++blue_px;
    }
    delete[] buf;
    tinyWebWindowDestroy(win);
    tinyShutdown();
    fprintf(stderr, "[demo] shot=%s paint=%d distinct=%d blue_px=%d\n", shot,
            st == TINY_OK, distinct, blue_px);
    bool pass = st == TINY_OK && distinct > 5000 && blue_px > 3000;
    fprintf(stderr, pass ? "DEMO PASS\n" : "DEMO FAIL\n");
    return pass ? 0 : 9;
  }

  tinyWebWindowRunMessageLoop();
  tinyWebWindowDestroy(win);
  tinyShutdown();
  return 0;
}

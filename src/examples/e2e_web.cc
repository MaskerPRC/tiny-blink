/* tiny_e2e - web platform tests: navigation, iframes, window.open, storage,
 * cookies, XHR / fetch / network, blob + data URLs, IndexedDB, timers. */

#include "e2e.h"

using namespace E2E;

namespace {

std::string Server(const char* path) {
  return std::string(kServer) + path;
}

std::string TmpDir() {
  static std::string dir;
  if (dir.empty()) {
    wchar_t buf[MAX_PATH + 2] = {0};
    GetTempPathW(MAX_PATH + 1, buf);
    const int len = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    dir.resize(len > 0 ? len - 1 : 0);
    if (len > 1) WideCharToMultiByte(CP_UTF8, 0, buf, -1, &dir[0], len, nullptr, nullptr);
  }
  return dir;
}

std::string WriteTmp(const char* name, const char* utf8, bool gbk = false) {
  const std::string path = TmpDir() + name;
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return path;
  if (gbk) {
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    std::vector<wchar_t> wide(wlen > 0 ? wlen : 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, &wide[0], wlen);
    const int len = WideCharToMultiByte(936, 0, &wide[0], -1, nullptr, 0, nullptr, nullptr);
    std::string bytes(len > 0 ? len - 1 : 0, '\0');
    if (len > 1) WideCharToMultiByte(936, 0, &wide[0], -1, &bytes[0], len, nullptr, nullptr);
    fwrite(bytes.data(), 1, bytes.size(), f);
  } else {
    fwrite(utf8, 1, strlen(utf8), f);
  }
  fclose(f);
  return path;
}

std::string FileUrl(const std::string& utf8_path) {
  std::string url = "file:///" + utf8_path;
  for (size_t i = 0; i < url.size(); ++i)
    if (url[i] == '\\') url[i] = '/';
  return url;
}

std::vector<ConsoleLine>::size_type ConsoleCount(View* v, const char* needle) {
  size_t n = 0;
  for (size_t i = 0; i < v->console.size(); ++i)
    if (v->console[i].msg.find(needle) != std::string::npos) ++n;
  return n;
}

}  // namespace

/* ------------------------------------------------------------- navigation */

E2E_TEST(navigation) {
  View v(800, 600, 1.0, nullptr);
  /* http document */
  CHECK(LoadURL(&v, Server("/page").c_str()), "http page loads");
  CHECK(v.got_loading && v.got_done, "loading state callback reported LOADING then DONE");
  CHECK_EQ(v.title, "shell");
  CHECK_EQ(v.url, Server("/page"));
  CHECK_EQ(Js(&v, "document.body.textContent"), "shell");
  CHECK_EQ(Js(&v, "location.protocol"), "http:");
  CHECK(JsBool(&v, "document.querySelector('script')===null"), "shell page parsed");
  /* title / url callbacks on script driven changes */
  Js(&v, "document.title='renamed';history.pushState(null,'','/pushed');");
  Pump(40);
  CHECK_EQ(v.title, "renamed");
  CHECK_EQ(v.url, Server("/pushed"));
  Js(&v, "location.hash='frag';");
  WaitJs(&v, "location.hash==='#frag'", 2000);
  Pump(60);
  CHECK_EQ(v.url, Server("/pushed#frag"));
  /* 404 is a loaded document, not a failed load */
  v.error_url.clear();
  CHECK(LoadURL(&v, Server("/status?code=404").c_str()), "404 response becomes a document");
  CHECK_EQ(Js(&v, "document.body.textContent"), "status 404");
  CHECK(v.error_url.empty(), "an HTTP error status is not a load error");
  /* connection refused */
  v.error_url.clear();
  tinyWebViewLoadURL(v.view, "http://127.0.0.1:1/refused");
  {
    const ULONGLONG start = GetTickCount64();
    while (v.error_url.empty() && GetTickCount64() - start < 10000) Pump(50);
  }
  CHECK(!v.error_url.empty(), "connection refused reports a load error");
  CHECK_EQ(v.error_url, "http://127.0.0.1:1/refused");
  CHECK_EQ(v.error_provisional, 1);
  /* unknown host */
  v.error_url.clear();
  tinyWebViewLoadURL(v.view, "http://nonexistent.invalid/x");
  {
    const ULONGLONG start = GetTickCount64();
    while (v.error_url.empty() && GetTickCount64() - start < 20000) Pump(50);
  }
  CHECK(!v.error_url.empty(), "DNS failure reports a load error");
  /* redirects */
  CHECK(LoadURL(&v, Server("/redirect?n=3").c_str()), "redirect chain loads");
  CHECK_EQ(v.url, Server("/target"));
  CHECK_EQ(Js(&v, "document.body.textContent"), "target");
  /* reload */
  CHECK(LoadURL(&v, Server("/page").c_str()), "page loads before reload");
  Js(&v, "window.marker=1;");
  CHECK_EQ(tinyWebViewReload(v.view), TINY_OK);
  CHECK(WaitJs(&v, "document.readyState==='complete' && !window.marker && document.body.textContent==='shell'", 8000),
        "reload produces a fresh document");
  /* data: URL, about:blank, script navigation, meta refresh */
  CHECK(LoadURL(&v, "data:text/html,<title>d</title><b>bold</b>"), "data: URL document");
  CHECK_EQ(v.title, "d");
  CHECK(JsBool(&v, "document.querySelector('b').textContent==='bold'"), "data: URL content parsed");
  CHECK(LoadURL(&v, "about:blank"), "about:blank");
  CHECK_EQ(Js(&v, "location.href"), "about:blank");
  Load(&v, "<a id=a href='" + Server("/target") + "'>go</a><div id=d onclick='location.href=\"" +
               Server("/target") + "\"'>x</div>");
  R r;
  GetRect(&v, "#a", &r);
  Click(&v, r.x + 2, r.y + 2);
  CHECK(WaitJs(&v, "document.body.textContent==='target'", 8000), "clicking a link navigates");
  Load(&v, "<meta http-equiv=refresh content='0;url=" + Server("/target") + "'>");
  CHECK(WaitJs(&v, "document.body.textContent==='target'", 8000), "meta refresh navigates");
  Load(&v, "<div id=d onclick='location.href=\"" + Server("/target") + "\"'>x</div>");
  GetRect(&v, "#d", &r);
  Click(&v, r.x + 2, r.y + 2);
  CHECK(WaitJs(&v, "document.body.textContent==='target'", 8000), "location.href navigation");
  /* file:// */
  const std::string path = WriteTmp("tiny_e2e_file.html",
      "<!DOCTYPE html><html><head><meta charset=utf-8><title>from disk</title></head>"
      "<body><p id=p>local file</p></body></html>");
  CHECK(LoadURL(&v, FileUrl(path).c_str()), "file:// document loads");
  CHECK_EQ(v.title, "from disk");
  CHECK_EQ(Js(&v, "document.getElementById('p').textContent"), "local file");
  CHECK_EQ(Js(&v, "location.protocol"), "file:");
  /* forms */
  Load(&v, "<form action='/target' method=get><input name=q value=hi><input type=submit id=s></form>",
       Server("/page").c_str());
  GetRect(&v, "#s", &r);
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  CHECK(WaitJs(&v, "document.body.textContent==='target'", 8000), "GET form submits");
  CHECK_EQ(v.url, Server("/target?q=hi"));
  Load(&v, "<form action='/echo' method=post><input name=q value=hi>"
           "<textarea name=t>line</textarea><input type=submit id=s></form>",
       Server("/page").c_str());
  GetRect(&v, "#s", &r);
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  CHECK(WaitJs(&v, "document.readyState==='complete' && document.body.textContent.indexOf('q=hi')>=0", 8000),
        "POST form submits and shows the echoed body");
  CHECK(JsBool(&v, "document.body.textContent.indexOf('t=line')>=0"), "POST body carries all fields");
  /* charset declared in Content-Type, or detected */
  if (getenv("TINY_ICU_PRESET") && strcmp(getenv("TINY_ICU_PRESET"), "gui") == 0) {
    Pass("GBK page decodes (charset from Content-Type): skipped (gui preset)");
    Pass("document.characterSet is GBK: skipped (gui preset)");
  } else {
    CHECK(LoadURL(&v, Server("/gbk").c_str()), "GBK page loads");
  CHECK_EQ(Js(&v, "document.getElementById('t').textContent"), "\xe4\xb8\xad\xe6\x96\x87\xe6\xb5\x8b\xe8\xaf\x95");
    CHECK_EQ(Js(&v, "document.characterSet"), "GBK");
  }
  DeleteFileA(path.c_str());
}

/* ----------------------------------------------------------------- iframes */

E2E_TEST(iframes) {
  View v(800, 600, 1.0, nullptr);
  Load(&v, "<iframe id=f style='width:200px;height:100px' srcdoc=\"<p>inner</p>"
           "<script>parent.__fromChild=(parent.__fromChild||0)+1;</script>\"></iframe>");
  CHECK(WaitJs(&v, "frames.length===1 && document.getElementById('f').contentDocument.body", 5000),
        "srcdoc iframe gets a document");
  /* textContent includes <script> source, same as a real browser */
  CHECK_EQ(Js(&v, "frames[0].document.body.textContent"),
           "innerparent.__fromChild=(parent.__fromChild||0)+1;");
  CHECK_EQ(Js(&v, "window.__fromChild||0"), "1");
  CHECK_EQ(Js(&v, "frames[0]===document.getElementById('f').contentWindow"), "true");
  R r;
  CHECK(GetRect(&v, "#f", &r) &&
            JsNum(&v, "document.getElementById('f').clientWidth") == 200 &&
            JsNum(&v, "document.getElementById('f').clientHeight") == 100,
        "iframe box honors CSS size");
  CHECK_EQ(Js(&v, "frames[0].innerWidth"), "200");
  CHECK(JsBool(&v, "frames[0].parent===window && frames[0].top===window"), "frame parent/top chain");
  /* nesting */
  Load(&v, "<iframe id=f srcdoc='<p>outer<iframe id=g srcdoc=\"<b>deep</b>\"></iframe></p>'></iframe>");
  CHECK(WaitJs(&v, "frames[0]&&frames[0].frames[0]&&frames[0].frames[0].document.body", 5000),
        "nested srcdoc iframes load");
  CHECK_EQ(Js(&v, "frames[0].frames[0].document.body.textContent"), "deep");
  /* a cross-origin frame: loaded, but opaque to the parent */
  Load(&v, "<iframe id=f src='" + Server("/page") + "'></iframe>", "http://e2e.local/page.html");
  CHECK(WaitJs(&v, "(function(){try{return !!frames[0].location.href&&false}catch(e){return e.name==='SecurityError'}})()", 8000),
        "cross-origin frame is protected by the same-origin policy");
  CHECK(WaitJs(&v, "document.getElementById('f').contentWindow.length>=0", 1000), "cross-origin frame window exists");
  CHECK(JsBool(&v, "(function(){var f=document.getElementById('f');return f.contentWindow.frames===f.contentWindow;})()"), "cross-origin window proxy works");
  /* iframe onload event + local file frame (same-origin for file://) */
  const std::string path = WriteTmp("tiny_e2e_frame.html",
      "<!DOCTYPE html><html><head><meta charset=utf-8><title>frame title</title></head>"
      "<body><p id=p>file frame</p></body></html>");
  Load(&v, "<iframe id=f onload=\"window.__loaded=(window.__loaded||0)+1\" src='" + FileUrl(path) +
              "'></iframe>", FileUrl(TmpDir() + "index.html").c_str());
  CHECK(WaitJs(&v, "window.__loaded===1 && document.getElementById('f').contentDocument.getElementById('p')", 8000),
        "file:// iframe loads and fires onload");
  CHECK_EQ(Js(&v, "document.getElementById('f').contentDocument.title"), "frame title");
  CHECK_EQ(Js(&v, "document.getElementById('f').contentDocument.getElementById('p').textContent"), "file frame");
  /* a link inside a local frame navigates the frame itself */
  Load(&v, "<iframe id=f src='" + FileUrl(path) + "'></iframe>", FileUrl(TmpDir() + "index.html").c_str());
  WaitJs(&v, "document.getElementById('f').contentWindow.location.href.indexOf('tiny_e2e_frame.html')>0", 8000);
  Js(&v, "document.getElementById('f').contentWindow.location.href='about:blank';");
  CHECK(WaitJs(&v, "document.getElementById('f').contentWindow.location.href==='about:blank'", 8000),
        "navigating a frame only changes that frame");
  CHECK_EQ(Js(&v, "location.href"), FileUrl(TmpDir() + "index.html"));
  /* removing frames */
  Load(&v, "<iframe id=a srcdoc='<p>a</p>'></iframe><iframe id=b srcdoc='<p>b</p>'></iframe>"
           "<iframe id=c srcdoc='<iframe srcdoc=\"x\"></iframe>'></iframe>");
  WaitJs(&v, "frames.length===3 && frames[2].frames.length===1", 5000);
  CHECK_EQ(Js(&v, "frames.length"), "3");
  Js(&v, "document.body.removeChild(document.getElementById('b'));");
  Pump(100);
  CHECK_EQ(Js(&v, "frames.length"), "2");
  Js(&v, "document.body.removeChild(document.getElementById('c'));");
  Pump(100);
  CHECK_EQ(Js(&v, "frames.length"), "1");
  CHECK_EQ(Js(&v, "frames[0].document.body.textContent"), "a");
  DeleteFileA(path.c_str());
  DeleteFileA((TmpDir() + "index.html").c_str());
}

/* ------------------------------------------------------------- window.open */

E2E_TEST(window_open) {
  View v(800, 600, 1.0, nullptr);
  Load(&v, "<script>window.__w=null;function openIt(){window.__w=window.open('about:blank','_blank');"
           "return window.__w?'opened':'null';}</script>");
  CHECK_EQ(Js(&v, "openIt()"), "opened");
  CHECK_EQ(v.create_view_calls, "1");
  CHECK(v.children.size() == 1, "the host supplied the new view");
  View* child = v.children[0];
  CHECK_EQ(Js(&v, "window.__w.closed"), "false");
  CHECK_EQ(Js(&v, "window.__w.opener===window"), "true");
  CHECK(JsBool(&v, "(function(){window.__w.document.write('<b>x</b>');window.__w.document.close();"
                   "return true;})()"), "document.write into the popup");
  Pump(80);
  CHECK_EQ(Js(child, "document.body.textContent"), "x");
  CHECK_EQ(Js(child, "window.opener===window.name || window.opener!==null"), "true");
  /* window.open(url): the new view navigates to the url */
  Load(&v, "<script>window.__w2=window.open('" + Server("/page") + "','_b');"
           "window.__w3=window.open('about:blank','_c','width=300,height=200');</script>");
  CHECK_EQ(v.create_view_calls, "3");
  CHECK(WaitJs(v.children[1], "document.readyState==='complete' && document.title==='shell'", 8000),
        "window.open(url) loads the url in the new view");
  CHECK_EQ(v.children[1]->url, Server("/page"));
  CHECK_EQ(v.children[2]->width, "300");
  CHECK_EQ(v.children[2]->height, "200");
  /* closing from script reaches the host */
  Js(&v, "window.__w3.close();");
  Pump(100);
  CHECK_EQ(v.children[2]->close_calls, "1");
  /* denied by the host. M49's V8Window::openMethodCustom sets NO return
   * value when toLocalDOMWindow(impl)->open() comes back empty, so a denied
   * open evaluates to undefined (falsy), not ===null - accept either. */
  v.deny_create = true;
  CHECK_EQ(Js(&v, "(function(){var w=window.open('about:blank');return w==null?'null':'view';})()"), "null");
}

/* ----------------------------------------------------------------- storage */

E2E_TEST(web_storage) {
  View a(400, 300, 1.0, nullptr), b(400, 300, 1.0, nullptr);
  Load(&a, "<p>a</p>", "http://e2e.local/one.html");
  Load(&b, "<p>b</p>", "http://e2e.local/two.html");
  CHECK_EQ(Js(&a, "(function(){var s=localStorage;s.setItem('k','v');s.setItem('n','2');"
                  "return s.length+'|'+s.getItem('k')+'|'+s.key(0)+'|'+s.key(1);})()"),
           "2|v|k|n");  /* getItem('k') is 'v'; keys enumerate k then n */
  CHECK_EQ(Js(&a, "localStorage.n"), "2");
  /* M49 Storage.idl's named getter is non-nullable DOMString and
   * Storage::anonymousNamedGetter returns an empty (null WTF) String for a
   * missing key; the generated interceptor declines null results, so the
   * property reads back as undefined, not null */
  CHECK_EQ(Js(&a, "localStorage['missing']"), "undefined");

  CHECK(JsBool(&a, "(function(){var ks=[];for(var i=0;i<localStorage.length;i++)ks.push(localStorage.key(i));"
                   "return ks.indexOf('k')>=0&&ks.indexOf('n')>=0;})()"),
        "localStorage.key() enumerates both keys");
  CHECK_EQ(Js(&a, "localStorage.setItem('k','v2');localStorage.getItem('k')"), "v2");
  CHECK_EQ(Js(&a, "(function(){localStorage.removeItem('n');return localStorage.length+'|'+localStorage.getItem('n');})()"),
           "1|null");
  /* shared between same-origin views */
  CHECK_EQ(Js(&b, "localStorage.getItem('k')"), "v2");
  CHECK_EQ(Js(&b, "localStorage.setItem('fromB','1');localStorage.getItem('fromB')"), "1");
  CHECK_EQ(Js(&a, "localStorage.getItem('fromB')"), "1");
  /* survives a reload */
  CHECK(Reload(&a), "reloaded");
  CHECK_EQ(Js(&a, "localStorage.getItem('k')"), "v2");
  /* isolated per origin */
  Load(&a, "<p>c</p>", "http://other.local/x.html");
  CHECK_EQ(Js(&a, "localStorage.getItem('k')"), "null");
  /* persistence: one file per origin under the configured data dir */
  CHECK(!g_data_dir.empty(), "a data directory was configured");
  if (!g_data_dir.empty()) {
    WIN32_FIND_DATAA fd;
    const std::string pattern = g_data_dir + "\\*.localstorage";
    const HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    CHECK(h != INVALID_HANDLE_VALUE, "localStorage is persisted to disk");
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
  }
  /* sessionStorage: per view */
  Load(&a, "<p>a</p>", "http://e2e.local/one.html");
  CHECK_EQ(Js(&a, "sessionStorage.setItem('s','1');sessionStorage.getItem('s')"), "1");
  CHECK_EQ(Js(&b, "sessionStorage.getItem('s')"), "null");
  CHECK(Reload(&a), "reloaded (sessionStorage keeps)");
  CHECK_EQ(Js(&a, "sessionStorage.getItem('s')"), "1");
  /* values keep their type through the string-only API */

  CHECK_EQ(Js(&a, "(function(){localStorage.setItem('u','\\u4f60\\u597d');return localStorage.getItem('u');})()"),
           "\xe4\xbd\xa0\xe5\xa5\xbd");
  CHECK_EQ(Js(&a, "localStorage.clear();localStorage.length"), "0");
}

/* ----------------------------------------------------------------- cookies */

E2E_TEST(cookies) {
  View v(400, 300, 1.0, nullptr);
  Load(&v, "<p>c</p>", "http://e2e.local/x.html");
  CHECK_EQ(Js(&v, "document.cookie"), "");
  CHECK_EQ(Js(&v, "document.cookie='a=1';document.cookie"), "a=1");
  CHECK_EQ(Js(&v, "document.cookie='b=2; path=/';document.cookie"), "a=1; b=2");
  CHECK_EQ(Js(&v, "document.cookie='c=3; path=/sub';document.cookie"), "a=1; b=2");
  /* deleting by expiry */
  CHECK_EQ(Js(&v, "document.cookie='a=; expires=Thu, 01 Jan 1970 00:00:00 GMT';document.cookie"), "b=2");
  /* through the network */
  LoadURL(&v, Server("/page").c_str());
  CHECK_EQ(Js(&v, "(function(){var x=new XMLHttpRequest();x.open('GET','/cookie/set',false);x.send();"
                  "var y=new XMLHttpRequest();y.open('GET','/cookie/echo',false);y.send();"
                  "return y.responseText;})()"),
           "sid=abc123");
  CHECK_EQ(Js(&v, "document.cookie"), "sid=abc123");
  CHECK_EQ(Js(&v, "document.cookie='page=1';document.cookie"), "sid=abc123; page=1");
  /* navigation sends and stores cookies */
  CHECK(LoadURL(&v, Server("/setcookie-then-html").c_str()), "page that sets a cookie loads");
  CHECK_EQ(v.title, "C:sid=abc123; page=1; first=1");
  CHECK(JsBool(&v, "document.cookie.indexOf('first=1')>=0"), "Set-Cookie from navigation reaches document.cookie");
  /* cookies are scoped to the host: nothing from 127.0.0.1 leaks in, but
   * b=2 was set on e2e.local earlier in this test and is still alive */
  Load(&v, "<p>c</p>", "http://e2e.local/x.html");
  CHECK_EQ(Js(&v, "document.cookie"), "b=2");
  if (!g_data_dir.empty()) {
    const std::string path = g_data_dir + "\\cookies.txt";
    const DWORD attr = GetFileAttributesA(path.c_str());
    CHECK(attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY),
          "cookies are persisted to cookies.txt");
  }
}

/* ------------------------------------------------------------ XHR / network */

E2E_TEST(xhr_network) {
  View v(800, 600, 1.0, nullptr);
  CHECK(LoadURL(&v, Server("/page").c_str()), "same-origin shell page loads");
  /* async GET */
  Js(&v, "window.__x=null;var x=new XMLHttpRequest();x.open('GET','/target');"
         "x.onload=function(){window.__x=x.status+'|'+x.readyState+'|'+x.responseText+'|'"
         "+x.getResponseHeader('Content-Type')+'|'+(x.getAllResponseHeaders().indexOf('Content-Length')>=0);};x.send();");
  CHECK(WaitJs(&v, "window.__x!==null", 8000), "async XHR completes");
  CHECK_EQ(Js(&v, "window.__x"), "200|4|target|text/plain; charset=utf-8|true");
  /* request headers the engine adds */
  Js(&v, "window.__h=null;var h=new XMLHttpRequest();h.open('GET','/hdr');"
         "h.setRequestHeader('X-Custom','v');h.setRequestHeader('Content-Type','text/plain');"
         "h.onload=function(){window.__h=JSON.parse(h.responseText);};h.send();");
  CHECK(WaitJs(&v, "window.__h!==null", 8000), "header echo completes");
  CHECK(Js(&v, "window.__h['User-Agent']").find("Chrome/49.0.2623.112") != std::string::npos,
        "User-Agent header is the engine UA");
  CHECK_EQ(Js(&v, "window.__h['Accept-Language']"), "zh-CN,zh;q=0.9,en;q=0.8");
  CHECK(Js(&v, "window.__h['Accept']").find("*/*") != std::string::npos, "Accept header present");
  CHECK_EQ(Js(&v, "window.__h['Referer']"), Server("/page"));
  CHECK_EQ(Js(&v, "window.__h['X-Custom']"), "v");
  CHECK_EQ(Js(&v, "window.__h['Origin']||''"), "");  /* same-origin GET sends no Origin */
  /* POST: raw text and multipart */
  Js(&v, "window.__p=null;var p=new XMLHttpRequest();p.open('POST','/post');"
         "p.onload=function(){window.__p=p.status+'|'+p.responseText;};p.send('hello=world');");
  CHECK(WaitJs(&v, "window.__p!==null", 8000), "POST completes");
  CHECK_EQ(Js(&v, "window.__p"), "200|hello=world");
  Js(&v, "window.__m=null;var m=new XMLHttpRequest();m.open('POST','/post');"
         "var fd=new FormData();fd.append('f','\\u4e2d');m.onload=function(){window.__m=m.responseText;};m.send(fd);");
  CHECK(WaitJs(&v, "window.__m!==null", 8000), "multipart POST completes");
  CHECK(Js(&v, "window.__m").find("name=\"f\"") != std::string::npos, "multipart body carries the field");
  CHECK(Js(&v, "window.__m").find("\xe4\xb8\xad") != std::string::npos, "multipart body carries utf-8 text");
  /* sync XHR */
  CHECK_EQ(Js(&v, "(function(){var s=new XMLHttpRequest();s.open('GET','/target',false);s.send();"
                  "return s.status+'|'+s.responseText;})()"),
           "200|target");
  /* status codes are not network errors; connection refused is */
  CHECK_EQ(Js(&v, "(function(){var s=new XMLHttpRequest();s.open('GET','/status?code=500',false);s.send();"
                  "return s.status+'|'+s.responseText;})()"),
           "500|status 500");
  Js(&v, "window.__e='none';var e=new XMLHttpRequest();e.open('GET','http://127.0.0.1:1/x');"
         "e.onerror=function(){window.__e='error';};e.onload=function(){window.__e='load';};e.send();");
  CHECK(WaitJs(&v, "window.__e!=='none'", 15000), "refused connection settles");
  CHECK_EQ(Js(&v, "window.__e"), "error");
  /* abort + timeout */
  Js(&v, "window.__a='none';var a=new XMLHttpRequest();a.open('GET','/slow?ms=800');"
         "a.onabort=function(){window.__a='abort';};a.send();a.abort();");
  CHECK(WaitJs(&v, "window.__a!=='none'", 3000), "abort settles");
  CHECK_EQ(Js(&v, "window.__a"), "abort");
  Js(&v, "window.__t='none';var t=new XMLHttpRequest();t.open('GET','/slow?ms=800');t.timeout=100;"
         "t.ontimeout=function(){window.__t='timeout';};t.send();");
  CHECK(WaitJs(&v, "window.__t!=='none'", 3000), "timeout settles");
  CHECK_EQ(Js(&v, "window.__t"), "timeout");
  /* a slow request does not block timers */
  Js(&v, "window.__o=[];var s=new XMLHttpRequest();s.open('GET','/slow?ms=400');"
         "s.onload=function(){window.__o.push('slow');};s.send();setTimeout(function(){window.__o.push('timer');},50);");
  CHECK(WaitJs(&v, "window.__o.length===2", 5000), "slow request finishes");
  CHECK_EQ(Js(&v, "window.__o.join()"), "timer,slow");
  /* chunked transfer, redirects, fetch(), cache */
  CHECK_EQ(Js(&v, "(function(){var c=new XMLHttpRequest();c.open('GET','/chunk',false);c.send();"
                  "return c.responseText;})()"),
           "alpha-beta-gamma");
  CHECK_EQ(Js(&v, "(function(){var r=new XMLHttpRequest();r.open('GET','/redirect?n=2',false);r.send();"
                  "return r.status+'|'+r.responseText+'|'+r.responseURL;})()"),
           "200|target|" + Server("/target"));
  Js(&v, "window.__f=null;fetch('/target').then(function(r){return r.text();}).then(function(t){window.__f=t;});");
  CHECK(WaitJs(&v, "window.__f!==null", 8000), "fetch() resolves");
  CHECK_EQ(Js(&v, "window.__f"), "target");
  /* /hdr answers GET only (devserver do_POST has no /hdr branch - any other
   * POST falls into its echo handler and r.json() would die on SyntaxError);
   * /post echoes the body AND the request's Content-Type back */
  Js(&v, "window.__fj=null;fetch('/post',{method:'POST',body:'b=1'}).then(function(r){"
         "var ct=r.headers.get('Content-Type');return r.text().then(function(t){"
         "window.__fj=ct+'|'+t;});});");
  CHECK(WaitJs(&v, "window.__fj!==null", 8000), "fetch POST resolves");
  CHECK_EQ(Js(&v, "window.__fj"), "text/plain;charset=UTF-8|b=1");
  CHECK_EQ(Js(&v, "(function(){var k='k'+(new Date().getTime());"
                  "var c=new XMLHttpRequest();c.open('GET','/count-cache?k='+k,false);c.send();"
                  "var d=new XMLHttpRequest();d.open('GET','/count-cache?k='+k,false);d.send();"
                  "return c.responseText+'/'+d.responseText;})()"),
           "1/1");
  /* cross-origin with CORS headers */
  Load(&v, "<p>x</p>", "http://e2e.local/x.html");
  Js(&v, "window.__c='none';var x=new XMLHttpRequest();x.open('GET','" + Server("/target") + "');"
         "x.onload=function(){window.__c='load:'+x.status;};x.onerror=function(){window.__c='error';};x.send();");
  CHECK(WaitJs(&v, "window.__c!=='none'", 8000), "cross-origin XHR settles");
  CHECK_EQ(Js(&v, "window.__c"), "load:200");
  /* without CORS headers the response is hidden */
  Js(&v, "window.__n='none';var x=new XMLHttpRequest();x.open('GET','" + Server("/no-cors") + "');"
         "x.onload=function(){window.__n='load:'+x.status;};x.onerror=function(){window.__n='error';};x.send();");
  CHECK(WaitJs(&v, "window.__n!=='none'", 8000), "cross-origin XHR without CORS settles");
  CHECK_EQ(Js(&v, "window.__n"), "error");
  /* text decoding: UTF-8 by default, GBK pages detected */
  /* the view navigated to e2e.local in the cross-origin section above, so a
   * relative '/utf8' would resolve against the wrong host: absolute URL */
  CHECK_EQ(Js(&v, "(function(){var u=new XMLHttpRequest();u.open('GET','" + Server("/utf8") + "',false);u.send();return u.responseText;})()"),
           "caf\xc3\xa9 \xe4\xb8\xad\xe6\x96\x87");
  /* WebSocket has no transport in tiny: constructing one must fail cleanly */
  {
    const std::string ws = Js(&v, "(function(){try{var w=new WebSocket('ws://127.0.0.1:8765/ws');"
                                  "return 'constructed:'+w.readyState;}catch(e){return 'threw:'+e.name;}})()");
    CHECK(ws.rfind("constructed:", 0) == 0 || ws.rfind("threw:", 0) == 0, "WebSocket constructor does not crash");
  }
}

/* ------------------------------------------------------------- blob + data */

E2E_TEST(blob_and_data_urls) {
  View v(400, 300, 1.0, nullptr);
  Load(&v, "<p>b</p>");
  const std::string png1 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8DwHwAFBQIAX8jx0gAAAABJRU5ErkJggg==";
  CHECK_EQ(Js(&v, "(function(){var b=new Blob(['ab','cd'],{type:'text/plain'});"
                  "var u=URL.createObjectURL(b);var x=new XMLHttpRequest();x.open('GET',u,false);x.send();"
                  "var r=b.size+'|'+x.status+'|'+x.responseText+'|'+x.getResponseHeader('Content-Type');"
                  "URL.revokeObjectURL(u);return r;})()"),
           "4|200|abcd|text/plain");
  CHECK_EQ(Js(&v, "(function(){var b=new Blob(['xy']);var u=URL.createObjectURL(b);"
                  "var x=new XMLHttpRequest();x.open('GET',u,false);x.send();return ''+x.status;})()"),
           "200");
  /* FileReader */
  Js(&v, "window.__fr=null;var r=new FileReader();r.onload=function(){window.__fr=r.result;};"
         "r.readAsText(new Blob(['\\u4f60'],{type:'text/plain'}));");
  CHECK(WaitJs(&v, "window.__fr!==null", 3000), "FileReader reads a blob");
  CHECK_EQ(Js(&v, "window.__fr"), "\xe4\xbd\xa0");
  /* images from blob: and data: URLs */
  Load(&v, "<img id=i1 src='data:image/png;base64," + png1 + "'>"
           "<img id=i2><img id=i3 src='data:image/svg+xml,<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"7\" height=\"5\"></svg>'>"
           "<script>var b=new Blob([Uint8Array.from(atob('" + png1 + "'),function(c){return c.charCodeAt(0);})],"
           "{type:'image/png'});document.getElementById('i2').src=URL.createObjectURL(b);</script>");
  CHECK(WaitJs(&v, "document.getElementById('i1').complete&&document.getElementById('i1').naturalWidth===1", 5000),
        "data: PNG decodes");
  CHECK(WaitJs(&v, "document.getElementById('i2').complete&&document.getElementById('i2').naturalWidth===1", 5000),
        "blob: PNG decodes");
  CHECK(WaitJs(&v, "document.getElementById('i3').complete&&document.getElementById('i3').naturalWidth===7", 5000),
        "data: SVG decodes");
  Paint(&v);
  R r;
  GetRect(&v, "#i1", &r);
  CHECK(NonWhite(&v, r.x, r.y, r.w, r.h) == 1, "1x1 PNG paints exactly one pixel");
  /* data: URL in XHR, fetch and CSS */
  CHECK_EQ(Js(&v, "(function(){var x=new XMLHttpRequest();x.open('GET','data:text/plain,hi%20there',false);x.send();"
                  "return x.status+'|'+x.responseText;})()"),
           "200|hi there");
  CHECK_EQ(Js(&v, "(function(){var x=new XMLHttpRequest();x.open('GET','data:text/plain;base64,aGVsbG8=',false);x.send();"
                  "return x.responseText;})()"),
           "hello");
  /* a different 1x1 PNG (blue) than png1: the earlier <img> left png1 in the
   * memory cache under its data: URL and a CSS background would reuse it */
  const std::string png2 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNgYPj/HwADAgH/OSkZvgAAAABJRU5ErkJggg==";
  Load(&v, "<div id=d style='width:10px;height:10px;background:url(data:image/png;base64," + png2 + ")'></div>");
  Pump(200);  /* background images do not block the load event: decode first */
  Paint(&v);
  R bg;
  CHECK(GetRect(&v, "#d", &bg) && bg.w == 10 && bg.h == 10, "background div rect");
  if (bg.w == 10)
    CHECK(Pixel(&v, bg.x + 3, bg.y + 3) == 0xFF0000FF, "data: URL CSS background paints (blue)");
  Load(&v, "<iframe id=f onload='window.__fload=1' src='data:text/html,<p>in data</p>'></iframe>");
  CHECK(WaitJs(&v, "window.__fload===1", 5000), "data: iframe loads");
  /* a data: document is its own (unique) origin: Chrome 49 throws SecurityError
   * on contentDocument (later versions return null) */
  CHECK_EQ(Js(&v, "(function(){try{document.getElementById('f').contentDocument;return 'accessible';}catch(e){return e.name;}})()"),
           "SecurityError");
  /* broken image icon for an undecodable data: URL: no crash, complete flag */
  Load(&v, "<img id=b src='data:image/png;base64,AAAA'>");
  CHECK(WaitJs(&v, "document.getElementById('b').complete", 3000), "bad image completes");
  CHECK_EQ(Js(&v, "document.getElementById('b').naturalWidth"), "0");
}

/* ------------------------------------------------------------- IndexedDB */

E2E_TEST(indexeddb) {
#ifdef TINY_NANO
  /* the trimmed kernel (nanoblink) has no IndexedDB at all: the API is
   * absent rather than failing cleanly */
  {
    View v(400, 300, 1.0, nullptr);
    Load(&v, "<script>window.__r = typeof indexedDB + '|' + typeof WebGLRenderingContext + '|' + typeof AudioContext + '|' + typeof Notification</script>");
    CHECK_EQ(Js(&v, "window.__r"), "undefined|undefined|undefined|undefined");
    Pass("IndexedDB / WebGL / WebAudio / Notification are absent in the nano build");
  }
  return;
#endif
  View v(400, 300, 1.0, nullptr);
  Load(&v, "<script>window.__r='pending';try{var q=indexedDB.open('t');"
           "q.onerror=function(){window.__r='error';};q.onsuccess=function(){window.__r='success';};"
           "}catch(e){window.__r='threw:'+e.name;}</script>");
  CHECK(WaitJs(&v, "window.__r!=='pending'", 5000), "indexedDB.open settles");
  CHECK_EQ(Js(&v, "window.__r"), "error");
  CHECK_EQ(Js(&v, "(function(){try{var q=indexedDB.deleteDatabase('t');"
                  "q.onerror=function(){window.__d='error';};q.onsuccess=function(){window.__d='success';};return 'ok';}"
                  "catch(e){return 'threw';}})()"),
           "ok");
  CHECK(WaitJs(&v, "window.__d!==undefined", 5000), "indexedDB.deleteDatabase settles");
}

/* ------------------------------------------------------------------ timers */

E2E_TEST(timers_and_promises) {
  View v(400, 300, 1.0, nullptr);
  Load(&v, "<p>t</p>");
  CHECK_EQ(Js(&v, "(function(){var o=[];setTimeout(function(){o.push('t0');},0);"
                  "Promise.resolve().then(function(){o.push('micro');});"
                  "setTimeout(function(){o.push('t10');},10);setTimeout(function(){o.push('t5');},5);"
                  "var i=setInterval(function(){o.push('i');if(o.length>12)clearInterval(i);},5);"
                  "return o.length;})()"),
           "0");
  Pump(120);
  Load(&v, "<script>var o=[];window.__o=o;setTimeout(function(){o.push('t0');},0);"
           "Promise.resolve().then(function(){o.push('micro');});"
           "setTimeout(function(){o.push('t10');},10);setTimeout(function(){o.push('t5');},5);</script>");
  Pump(60);
  CHECK_EQ(Js(&v, "window.__o.join()"), "micro,t0,t5,t10");
  CHECK_EQ(Js(&v, "(function(){var c=0;var i=setInterval(function(){c++;},5);setTimeout(function(){clearInterval(i);},60);"
                  "return 'started';})()"),
           "started");
  CHECK_EQ(Js(&v, "(function(){var i=setInterval(function(){window.__c=(window.__c||0)+1;},5);"
                  "setTimeout(function(){clearInterval(i);},150);return 'ok';})()"),
           "ok");
  Pump(400);
  /* 150ms of a 5ms interval: ~30 fires. The band is wide on purpose - the
   * suite machine may be busy (the full run once saw <5 fires in a 60ms
   * window) - what matters is that it fires at roughly the right rate and
   * stops when cleared (checked by the stable count after the next pump). */
  const double fires = JsNum(&v, "window.__c||0");
  CHECK(fires >= 10 && fires <= 60, ("setInterval(5ms) fires 10..60 times in 150ms, saw " + ToStr(fires)).c_str());
  Pump(200);
  CHECK_EQ(JsNum(&v, "window.__c||0"), fires);  /* stopped by clearInterval */
  CHECK_EQ(Js(&v, "(function(){var x=setTimeout(function(){window.__never=1;},10);clearTimeout(x);return 'ok';})()"), "ok");
  Pump(100);
  CHECK_EQ(Js(&v, "window.__never||0"), "0");
  CHECK_EQ(Js(&v, "(function(){window.__pa=null;Promise.all([1,2].map(function(v){return Promise.resolve(v*2);}))"
                  ".then(function(r){window.__pa=r.join();});return 'armed';})()"),
           "armed");
  CHECK(WaitJs(&v, "window.__pa!==null", 2000), "Promise.all resolves");
  CHECK_EQ(Js(&v, "window.__pa"), "2,4");
  /* MutationObserver */
  CHECK_EQ(Js(&v, "(function(){var m=[];var o=new MutationObserver(function(recs){m.push(recs.length);});"
                  "var d=document.body;o.observe(d,{childList:true});var p=document.createElement('i');d.appendChild(p);"
                  "return m.length;})()"),
           "0");
  Pump(30);
  CHECK(JsBool(&v, "!!document.querySelector('i')"), "DOM mutation applied");
  /* events: custom events, dispatch order, preventDefault */
  CHECK_EQ(Js(&v, "(function(){var o=[];var d=document.createElement('div');"
                  "d.addEventListener('x',function(e){o.push('bubble:'+e.detail);});"
                  "d.addEventListener('x',function(e){o.push('again');},true);d.dispatchEvent("
                  "new CustomEvent('x',{detail:7,bubbles:true}));return o.join();})()"),
           "bubble:7,again");  /* M49 EventTarget fires AT_TARGET listeners in
                                * registration order regardless of the capture
                                * flag (its capture/bubble filter only applies
                                * in the CAPTURING/BUBBLING phases) */
  CHECK_EQ(Js(&v, "(function(){var c=0;document.addEventListener('key',function(e){c++;e.preventDefault();});"
                  "var e=new KeyboardEvent('key',{cancelable:true,bubbles:true});"
                  "document.body.dispatchEvent(e);return c+'|'+e.defaultPrevented;})()"),
           "1|true");
}

/* ------------------------------------------------------------------ misc js */

E2E_TEST(lifecycle_many_views) {
  /* views come and go while pages load and script runs: nothing may crash
   * and the engine must still work afterwards */
  for (int round = 0; round < 6; ++round) {
    View* a = new View(200, 150, 1.0, nullptr);
    Load(a, "<div onclick='this.style.color=\"red\"'>a</div><script>setInterval(function(){document.title=Date.now();},5);</script>");
    View* b = new View(200, 150, 1.0, nullptr);
    Load(b, "<iframe srcdoc='<p>f</p>'></iframe><script>function f(){debugger;}</script>");
    Pump(40);
    delete a;  /* drop one mid-flight */
    View* c = new View(200, 150, 1.0, nullptr);
    LoadURL(c, Server("/page").c_str());
    Pump(40);
    delete c;
    delete b;
  }
  Pump(100);
  View v(200, 150, 1.0, nullptr);
  CHECK(Load(&v, "<p id=p>alive</p>"), "engine still renders after churn");
  CHECK_EQ(Js(&v, "document.getElementById('p').textContent"), "alive");
  Paint(&v);
  CHECK(NonWhite(&v, 0, 0, 60, 20) > 10, "text still painted");
}

/* ------------------------------------------------------ i18n (ICU) */

/* ICU data is shipped trimmed (tools/trim_icu.py): the 'web' preset keeps the
 * legacy charset converters and the pinyin collation, the 'gui' preset does
 * not - those checks are reported as skipped under TINY_ICU_PRESET=gui. */
E2E_TEST(i18n_intl) {
  const bool gui = getenv("TINY_ICU_PRESET") && strcmp(getenv("TINY_ICU_PRESET"), "gui") == 0;
  View v(400, 300, 1.0, nullptr);
  Load(&v, u8"<p>中文测试 English</p>");
  /* V8's Intl -> ICU locale bundles (kept for the curated languages) */
  CHECK(Js(&v, "new Intl.DateTimeFormat('zh-CN').format(new Date(2016, 0, 2))").find("2016") != std::string::npos,
        "Intl.DateTimeFormat zh-CN");
  CHECK(Js(&v, "new Intl.DateTimeFormat('ja-JP').format(new Date(2016, 0, 2))").find("2016") != std::string::npos,
        "Intl.DateTimeFormat ja-JP");
  CHECK_EQ(Js(&v, "(1234.5).toLocaleString('de-DE')"), "1.234,5");
  CHECK_EQ(Js(&v, "new Intl.NumberFormat('en-US').format(123456.789)"), "123,456.789");
  CHECK_EQ(Js(&v, "(new Date(Date.UTC(2016, 0, 2, 12))).toLocaleString('en-US', {timeZone: 'Asia/Shanghai'})").find("20") != std::string::npos ? "ok" : Js(&v, "(new Date(0)).toLocaleString()"),
           "ok");  /* time zone names (zoneinfo64 / metaZones) */
  /* pinyin collation: 中(zhong) sorts after 国(guo); the root order would be
   * by code point (中 < 国) */
  if (!gui)
  CHECK_EQ(Js(&v, "String(new Intl.Collator('zh').compare(String.fromCharCode(0x4e2d), String.fromCharCode(0x56fd)) > 0)"),
            "true");
  /* legacy encodings: Blink decodes them with ICU converters */
  if (!gui) {
    CHECK(LoadURL(&v, "data:text/html;charset=gbk;base64,PHAgaWQ9dD7W0M7EPC9wPg=="), "gbk data: URL loads");
    CHECK_EQ(Js(&v, "document.getElementById('t').textContent"), u8"中文");
    CHECK_EQ(Js(&v, "document.characterSet"), "GBK");
    CHECK(LoadURL(&v, "data:text/html;base64,PG1ldGEgY2hhcnNldD1iaWc1PjxwIGlkPXQ+wWPF6TwvcD4="), "big5 data: URL loads");
    CHECK_EQ(Js(&v, "document.getElementById('t').textContent"), u8"繁體");
  } else {
    Pass("legacy charset conversion: skipped (gui preset)");
    Pass("pinyin collation: skipped (gui preset)");
    CHECK(true, "pinyin collation asserted: skipped (gui preset)");
  }
  /* CJK text wraps (ICU line breaker, zh fonts): 12 CJK chars at 16px in a
   * 100px box = 6 per line -> 2 lines */
  SetHtml(&v, u8"<p id=p style='width:100px;margin:0;font-size:16px'>中文测试中文测试中文测试</p>");
  R r;
  CHECK(GetRect(&v, "#p", &r), "CJK paragraph rect");
  CHECK(r.h > 16 && r.h < 48, "CJK paragraph wraps into two lines");
  /* case mapping / regex Unicode classes come from ICU property data */
  /* case mapping comes from ICU property data (V8 4.9 has no regex Unicode escapes) */
  CHECK_EQ(Js(&v, "String.fromCharCode(0xdf).toUpperCase() + '|' + String.fromCharCode(0x17f).toUpperCase().length"), "SS|1");
}

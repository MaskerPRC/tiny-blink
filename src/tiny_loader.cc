/* tiny URL loader (M5a): file:// scheme through the blink fetch pipeline.
 *
 * blink's ResourceFetcher asks Platform::createURLLoader() for every load.
 * We serve file:// from disk (deferred through the home-thread pump so the
 * blink state machine sees an async loader like content's) and fail
 * http(s) for now - WinHTTP lands in M5b.
 */

#include "tiny_internal.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <stdlib.h>
#include <string>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "base/files/file_util.h"
#include "tiny_body.h"
#include "tiny_devtools.h"
#include "tiny_services.h"
#include "third_party/WebKit/public/platform/WebTaskRunner.h"
#include "third_party/WebKit/public/platform/WebURLLoader.h"
#include "third_party/WebKit/public/platform/WebURLLoaderClient.h"
#include "third_party/WebKit/public/platform/WebURLRequest.h"
#include "third_party/WebKit/public/platform/WebURLResponse.h"
#include "third_party/WebKit/public/platform/WebURLError.h"
#include "url/gurl.h"

namespace tiny {
namespace internal {

/* defined in tiny_blink.cc - posts onto the home-thread pump (drained in
 * Tick). Declared here to avoid exposing pump internals in headers. */
void PostEngineTask(blink::WebTaskRunner::Task* task);
void PostTaskToCurrentPump(blink::WebTaskRunner::Task* task);
/* module-relative source tree root, also defined in tiny_blink.cc */
std::wstring TreeBase();

/* JS shim served at tiny://…/tiny_host_shim.js: defines the DevToolsHost
 * surface the M49 frontend (devtools.js) expects. isHostedMode=false makes
 * the frontend take its MainConnection path; sendMessageToEmbedder forwards
 * to the native window.__tinyEmbedder injected by tiny_blink.cc. */
static const char kHostShimJs[] =
    "(function(){\n"
    "if (window.DevToolsHost) return;\n"
    "window.DevToolsHost = {\n"
    "  sendMessageToEmbedder: function(m){ if (window.__tinyEmbedder) "
    "window.__tinyEmbedder(m); },\n"
    "  isHostedMode: function(){ return false; },\n"
    "  isUnderTest: function(){ return false; },\n"
    "  platform: function(){ return 'windows'; },\n"
    "  zoomFactor: function(){ return 1; },\n"
    "  convertLengthForEmbedder: function(x){ return x; },\n"
    "  getSelectionBackgroundColor: function(){ return '#3879d9'; },\n"
    "  getSelectionForegroundColor: function(){ return '#ffffff'; },\n"
    "  copyText: function(){},\n"
    "  isolatedFileSystem: function(){ return ''; },\n"
    "  setInjectedScriptForOrigin: function(){},\n"
    "  showContextMenuAtPoint: function(){},\n"
    "  upgradeDraggedFileSystemPermissions: function(){}\n"
    "};\n"
    "})();\n";

namespace {

const char* MimeForExtension(const std::string& path) {
  size_t dot = path.rfind('.');
  if (dot == std::string::npos) return "application/octet-stream";
  std::string ext = path.substr(dot + 1);
  if (ext == "html" || ext == "htm") return "text/html";
  if (ext == "js") return "application/javascript";
  if (ext == "css") return "text/css";
  if (ext == "json") return "application/json";
  if (ext == "png") return "image/png";
  if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
  if (ext == "gif") return "image/gif";
  if (ext == "svg") return "image/svg+xml";
  if (ext == "ico") return "image/x-icon";
  if (ext == "txt") return "text/plain";
  if (ext == "woff") return "font/woff";
  if (ext == "woff2") return "font/woff2";
  if (ext == "ttf") return "font/ttf";
  return "application/octet-stream";
}

/* minimal %XX unescape for file paths */
std::string Unescape(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size()) {
      int hi = in[i + 1], lo = in[i + 2];
      auto hexv = [](int c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      int h = hexv(hi), l = hexv(lo);
      if (h >= 0 && l >= 0) {
        out.push_back((char)(h * 16 + l));
        i += 2;
        continue;
      }
    }
    out.push_back(in[i]);
  }
  return out;
}

/* Win32 reader for tree paths (base::ReadFileToString fails on the mixed
 * "..\..\forward/slash" paths even though the OS accepts them). */
bool SlurpFileW(const std::wstring& path, std::string* out) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD size = GetFileSize(f, nullptr);
  out->resize(size);
  DWORD read_bytes = 0;
  bool ok = ReadFile(f, size ? &(*out)[0] : nullptr, size, &read_bytes,
                     nullptr) != FALSE;
  out->resize(read_bytes);
  CloseHandle(f);
  return ok;
}

/* devtools frontend rewrite: strip the CSP meta (script-src 'self' blocks
 * everything for non-http origins), inject devtools.js (the embedder
 * bridge) + our shim before the page's own scripts. */
void RewriteInspectorHtml(std::string* data) {
  std::string& d = *data;
  size_t csp = d.find("http-equiv=\"Content-Security-Policy\"");
  if (csp != std::string::npos) {
    size_t meta_start = d.rfind("<meta", csp);
    size_t meta_end = d.find(">", csp);
    if (meta_start != std::string::npos && meta_end != std::string::npos &&
        meta_start < csp && meta_end > csp)
      d.erase(meta_start, meta_end - meta_start + 1);
  }
  const char* inject =
      "<script src=\"devtools.js\"></script>"
      "<script src=\"tiny_host_shim.js\"></script>";
  size_t head = d.find("<head>");
  if (head == std::string::npos) head = 0;
  else head += 6;
  d.insert(head, inject);
}

/* The look of the built-in DevTools window can be adjusted without touching
 * the front-end itself: when the folder inspector.html was read from also
 * holds tiny_theme.js, it runs right after inspector.js - before the front-end
 * builds its widgets - and overlays its own styles (tiny_theme.css next to
 * it; tools/package.py ships both from tools/devtools_theme). No file, no
 * change. */
void InjectThemeScript(std::string* html, const std::wstring& front_dir) {
  if (GetFileAttributesW((front_dir + L"\\tiny_theme.js").c_str()) ==
      INVALID_FILE_ATTRIBUTES)
    return;
  /* after the inspector.js ELEMENT (not its opening tag: in between is where
   * its own text would go) */
  const size_t tag = html->find("src=\"inspector.js\"");
  const size_t close =
      tag == std::string::npos ? std::string::npos : html->find("</script>", tag);
  const size_t end =
      close == std::string::npos ? std::string::npos : html->find('>', close);
  if (end == std::string::npos) return;
  html->insert(end + 1, "<script src=\"tiny_theme.js\"></script>");
}

class LoaderTask;
bool ReadResource(const GURL& url, std::string* data, std::string* mime);

class TinyURLLoader : public blink::WebURLLoader {
 public:
  blink::WebURLLoaderClient* client_ = nullptr;
  bool cancelled_ = false;
  void* net_job_ = nullptr;  /* WinHTTP job when routed to tiny_net */
  BodyPipe* body_ = nullptr; /* fetch() reads the response from here */
  bool stream_body_ = false; /* request asked to stream (fetch(), blob:) */

  ~TinyURLLoader() override {
    if (net_job_) NetCancelJob(net_job_);
    if (body_) body_->Release();
  }

  /* sync loads (sync XHR) must complete INLINE - the pump can't run while
   * the main thread blocks inside send(). */
  void loadSynchronously(const blink::WebURLRequest& request,
                         blink::WebURLResponse& response,
                         blink::WebURLError& error,
                         blink::WebData& data_out) override {
    GURL url = GURL(request.url());
    /* real http(s) (anything but our own loopback devtools origin) is
     * fetched right here by WinHTTP's blocking API; see NetFetchSync */
    if ((url.SchemeIs("http") || url.SchemeIs("https")) &&
        !(url.SchemeIs("http") && url.host() == "127.0.0.1" &&
          url.EffectiveIntPort() == (int)GetStat(5))) {
      if (NetFetchSync(request, &response, &error, &data_out))
        return;
      return;
    }
    std::string data;
    std::string mime = MimeForExtension(url.path());
    bool ok = ReadResource(url, &data, &mime);
    if (!ok) {
      error.reason = -1;
      error.domain = blink::WebString::fromUTF8("tiny");
      error.localizedDescription =
          blink::WebString::fromUTF8("sync load failed / scheme unsupported");
      error.unreachableURL = blink::WebURL(url);
      return;
    }
    response.initialize();
    response.setURL(blink::WebURL(url));
    response.setMIMEType(blink::WebString::fromUTF8(mime.c_str()));
    response.setHTTPStatusCode(200);
    response.setHTTPStatusText(blink::WebString::fromUTF8("OK"));
    response.setExpectedContentLength(data.size());
    /* XHR getResponseHeader reads the header map, not MIMEType: carry the
     * type as a header like Chromium does (blob_url_request_job.cc adds
     * "Content-Type: <blob content type>") */
    if (!mime.empty())
      response.setHTTPHeaderField(blink::WebString::fromUTF8("Content-Type"),
                                  blink::WebString::fromUTF8(mime.c_str()));
    response.setHTTPHeaderField(
        blink::WebString::fromUTF8("Access-Control-Allow-Origin"),
        blink::WebString::fromUTF8("*"));
    data_out.assign(data.data(), data.size());
  }

  void loadAsynchronously(const blink::WebURLRequest& request,
                          blink::WebURLLoaderClient* client) override;

  void cancel() override {
    cancelled_ = true;
    if (body_) body_->Abort();
    if (net_job_) {
      NetCancelJob(net_job_);  /* cancels and releases the job */
      net_job_ = nullptr;
    }
  }
  void setDefersLoading(bool) override {}
  void setLoadingTaskRunner(blink::WebTaskRunner*) override {}

 private:
  friend class LoaderTask;
};

/* blink's main-resource state machine wants response -> (commit) -> data ->
 * finish as SEPARATE turns on the pump; a single task that fires all three
 * corrupts the loader state (crash in shouldContinueForResponse). */
class LoaderTask : public blink::WebTaskRunner::Task {
 public:
  enum Phase { kRespond, kData, kFinish, kFail };
  LoaderTask(TinyURLLoader* owner, Phase phase, const std::string& data,
             const std::string& mime, const GURL& url, bool ok)
      : owner_(owner),
        phase_(phase),
        data_(data),
        mime_(mime),
        url_(url),
        ok_(ok) {}

  void run() override {
    if (owner_->cancelled_) return;
    blink::WebURLLoaderClient* c = owner_->client_;
    if (!c) return;
    switch (phase_) {
      case kRespond: {
        blink::WebURLResponse response;
        response.initialize();
        response.setURL(blink::WebURL(url_));
        response.setMIMEType(blink::WebString::fromUTF8(mime_.c_str()));
        response.setHTTPStatusCode(200);
        response.setHTTPStatusText(blink::WebString::fromUTF8("OK"));
        response.setExpectedContentLength(data_.size());
        /* getResponseHeader reads the header map, not MIMEType: carry the
         * type as a header like Chromium does (blob_url_request_job.cc adds
         * "Content-Type: <blob content type>") */
        if (!mime_.empty())
          response.setHTTPHeaderField(blink::WebString::fromUTF8("Content-Type"),
                                      blink::WebString::fromUTF8(mime_.c_str()));
        /* every file/tiny URL is its own origin - the frontend's XHRs are
         * all "cross-origin"; let them all through */
        response.setHTTPHeaderField(
            blink::WebString::fromUTF8("Access-Control-Allow-Origin"),
            blink::WebString::fromUTF8("*"));
        c->didReceiveResponse(owner_, response,
                           owner_->stream_body_ ? NewBodyHandle(owner_->body_) : nullptr);
        break;
      }
      case kData:
        if (owner_->stream_body_) owner_->body_->Append(data_.data(), data_.size());
        if (data_.size())
          c->didReceiveData(owner_, data_.data(), (int)data_.size(),
                            (int)data_.size());
        break;
      case kFinish:
        if (owner_->body_) owner_->body_->Close();
        c->didFinishLoading(owner_, 0.0, data_.size());
        break;
      case kFail: {
        blink::WebURLError err;
        err.reason = -1;
        err.domain = blink::WebString::fromUTF8("tiny");
        err.localizedDescription =
            blink::WebString::fromUTF8("file read failed / scheme unsupported");
        err.unreachableURL = blink::WebURL(url_);
        if (owner_->body_) owner_->body_->Abort();
        c->didFail(owner_, err);
        break;
      }
    }
  }

 private:
  TinyURLLoader* owner_;
  Phase phase_;
  std::string data_, mime_;
  GURL url_;
  bool ok_;
};

/* shared scheme reader: file / tiny / blob / the devtools loopback origin
 * -> bytes in memory (and the mime type when it is not implied by the path) */
bool ReadResource(const GURL& url, std::string* data, std::string* mime) {
  bool ok = false;
  std::string& out = *data;
  if (url.SchemeIs("http") && url.host() == "127.0.0.1" &&
      url.EffectiveIntPort() == (int)GetStat(5)) {
    /* loopback http is served INTERNALLY (no sockets - a blocking socket
     * roundtrip to our own single-threaded server would deadlock): the
     * page gets a real http origin (normal XHR/CSP), we just read the
     * file. Root = devtools front_end dir. */
    std::string rel = Unescape(url.path());
    while (!rel.empty() && rel[0] == '/') rel = rel.substr(1);
    if (rel.empty()) rel = "inspector.html";
    std::wstring front_dir;  /* where the file was found: the theme sits there */
    if (rel.size() >= 17 &&
               rel.compare(rel.size() - 17, 17, "tiny_host_shim.js") == 0) {
      out = kHostShimJs;
      ok = true;
    } else {
      std::wstring wrel(rel.begin(), rel.end());
      for (size_t i = 0; i < wrel.size(); ++i)
        if (wrel[i] == L'/') wrel[i] = L'\\';
      /* The directory the remote debugging server serves from too
       * (TINY_DEVTOOLS_FE, next to the DLL / exe, the tree's out\devtools_fe).
       * This used to read the source tree only, so in a deployment without one
       * - the Node package, the kernel shipped inside an installer - the
       * built-in DevTools window never got past about:blank. */
      const std::wstring front_dirs[3] = {
          base::FilePath::FromUTF8Unsafe(devtools::WebRootUtf8()).value(),
          /* RELEASE frontend (built by scripts/build_applications.py
           * --debug 0): inspector.js inlines all autostart modules - the
           * source-mode async module chain (which dropped a 41-XHR batch in
           * our pump) is gone. */
          TreeBase() + L"\\out\\devtools_fe",
          /* the source front-end: devtools.js (the embedder bridge, which
           * RewriteInspectorHtml injects into inspector.html) and lazy
           * resources not in the release build */
          TreeBase() +
              L"\\third_party\\WebKit\\Source\\devtools\\front_end"};
      for (int i = 0; i < 3 && !ok; ++i) {
        ok = SlurpFileW(front_dirs[i] + L"\\" + wrel, &out);
        if (ok) front_dir = front_dirs[i];
      }
      if (getenv("TINY_DEBUG_LOADER")) {
        fprintf(stderr, "[loader] devtools %s -> %s (%u bytes)\n", rel.c_str(),
                ok ? "ok" : "MISSING", (unsigned)out.size());
        fflush(stderr);
      }
    }
    if (ok && rel.size() >= 14 &&
        rel.compare(rel.size() - 14, 14, "inspector.html") == 0) {
      RewriteInspectorHtml(&out);
      InjectThemeScript(&out, front_dir);
    }
  } else if (url.SchemeIs("file")) {
    std::string path = Unescape(url.path());
    if (path.size() > 2 && path[0] == '/' && path[2] == ':' &&
        path[1] >= 'A' && path[1] <= 'z')
      path = path.substr(1);  /* file:///C:/x -> C:/x */
    ok = base::ReadFileToString(base::FilePath::FromUTF8Unsafe(path), &out);
    if (ok && path.size() >= 14 &&
        path.compare(path.size() - 14, 14, "inspector.html") == 0)
      RewriteInspectorHtml(&out);
  } else if (url.SchemeIs("tiny")) {
    /* tiny://src/<tree-relative-path> - same-origin scheme for bundled UIs.
     * GURL keeps non-standard scheme paths verbatim INCLUDING the "//" and
     * our "src/" convention prefix - strip both. */
    std::string rel = Unescape(url.path());
    while (!rel.empty() && rel[0] == '/') rel = rel.substr(1);
    if (rel.rfind("src/", 0) == 0) rel = rel.substr(4);
    if (rel.size() >= 17 &&
        rel.compare(rel.size() - 17, 17, "tiny_host_shim.js") == 0) {
      out = kHostShimJs;
      ok = true;
    } else {
      std::wstring base = TreeBase();
      std::wstring wrel(rel.begin(), rel.end());  /* tree paths are ASCII */
      for (size_t i = 0; i < wrel.size(); ++i)
        if (wrel[i] == L'/') wrel[i] = L'\\';
      ok = SlurpFileW(base + L"\\" + wrel, &out);
      if (ok && rel.size() >= 14 &&
          rel.compare(rel.size() - 14, 14, "inspector.html") == 0)
        RewriteInspectorHtml(&out);
    }
  } else if (url.SchemeIs("data")) {
    /* M49 routes data: loads for XHR (Raw) and for main resources to the
     * embedder loader (ResourceFetcher::preCacheData returns null for both),
     * so decode here the way content's data: job would */
    blink::WebString mime16, charset;
    std::string body;
    if (services::ParseDataURL(blink::WebURL(url), &mime16, &charset, &body)) {
      out = body;
      *mime = mime16.utf8();
      ok = true;
    }
  } else if (url.SchemeIs("blob")) {
    /* URL.createObjectURL(): the bytes live in the engine's blob registry */
    ok = services::ReadBlob(url.spec(), mime, &out);
    if (ok && mime->empty()) *mime = "text/plain";
  }
  return ok;
}

static bool LoadResourceForDevTools(const std::string& url, std::string* body) {
  GURL g(url);
  if (!g.is_valid()) return false;
  const bool local = g.SchemeIs("file") || g.SchemeIs("tiny") || g.SchemeIs("blob") ||
                     (g.SchemeIs("http") && g.host() == "127.0.0.1" &&
                      g.EffectiveIntPort() == (int)GetStat(5));
  if (!local) return false;
  return ReadResource(g, body, nullptr);
}

void TinyURLLoader::loadAsynchronously(const blink::WebURLRequest& request,
                                       blink::WebURLLoaderClient* client) {
  client_ = client;
  if (!body_) body_ = BodyPipe::Create();
  stream_body_ = request.useStreamOnResponse();
  GURL url = GURL(request.url());
  /* real network: http/https except the in-process devtools origin */
  if ((url.SchemeIs("http") || url.SchemeIs("https")) &&
      !(url.SchemeIs("http") && url.host() == "127.0.0.1" &&
        url.EffectiveIntPort() == (int)GetStat(5))) {
    if (NetFetchAsync(this, request, client, &net_job_)) return;
    PostEngineTask(new LoaderTask(this, LoaderTask::kFail, std::string(), "",
                                  url, false));
    return;
  }
  std::string data;
  std::string mime = MimeForExtension(url.path());
  bool ok = ReadResource(url, &data, &mime);
  /* deliver across pump turns ON THE ORIGINATING THREAD'S PUMP (worker
   * loads must come back on the worker; main-thread loads on main) */
  if (!ok) {
    PostTaskToCurrentPump(
        new LoaderTask(this, LoaderTask::kFail, data, "", url, false));
    return;
  }
  PostTaskToCurrentPump(new LoaderTask(this, LoaderTask::kRespond, data, mime, url, true));
  PostTaskToCurrentPump(new LoaderTask(this, LoaderTask::kData, data, mime, url, true));
  PostTaskToCurrentPump(new LoaderTask(this, LoaderTask::kFinish, data, mime, url, true));
}

}  // namespace

/* exports for the loopback http server (tiny_httpd.cc) */
const char* TinyHostShimSource() {
  return kHostShimJs;
}
void TinyRewriteInspectorHtml(std::string* html) {
  RewriteInspectorHtml(html);
}

bool DevToolsLoadResource(const std::string& url, std::string* body) {
  return LoadResourceForDevTools(url, body);
}

blink::WebURLLoader* CreateTinyURLLoader() {
  return new TinyURLLoader();
}

}  // namespace internal
}  // namespace tiny

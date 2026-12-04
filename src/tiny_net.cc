/* tiny real-network loader (M5b): http/https via WinHTTP async.
 *
 * Per the recon contracts:
 *  - WINHTTP_FLAG_ASYNC session, one request handle per job.
 *  - WinHTTP status callbacks (IO threads) only deep-copy into event
 *    objects and PostEngineTask them; blink client callbacks fire
 *    exclusively on the home-thread pump, strictly ordered:
 *    willFollowRedirect* -> didReceiveResponse -> didReceiveData*
 *    -> didFinishLoading | didFail (exactly one terminal).
 *  - Redirects MANUAL (WINHTTP_DISABLE_REDIRECTS) with willFollowRedirect
 *    per hop (blink expects it; silent-follow breaks CORS cross-hop).
 *  - cancel(): set flag + close handles ON MAIN THREAD (closing inside a
 *    callback deadlocks); zero client callbacks after cancel.
 */

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <stdio.h>
#include <stdlib.h>

#include "tiny_internal.h"

#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>

#include "tiny_body.h"
#include "tiny_cookies.h"
#include "tiny_services.h"
#include "third_party/WebKit/public/platform/WebHTTPHeaderVisitor.h"
#include "third_party/WebKit/public/platform/WebURLLoader.h"
#include "third_party/WebKit/public/platform/WebURLLoaderClient.h"
#include "third_party/WebKit/public/platform/WebURLRequest.h"
#include "third_party/WebKit/public/platform/WebTaskRunner.h"
#include "third_party/WebKit/public/platform/WebURLResponse.h"
#include "third_party/WebKit/public/platform/WebURLError.h"
#include "url/gurl.h"

namespace tiny {
namespace internal {

void PostEngineTask(class blink::WebTaskRunner::Task* task);
/* TINY_DEBUG_NET=1: trace requests, redirect hops and responses (stderr) */
static bool NetTrace() {
  static const bool on = getenv("TINY_DEBUG_NET") != nullptr;
  return on;
}
static std::string ToStr_(int v) { char b[16]; _snprintf(b, sizeof(b), "%d", v); return b; }
static void NetLog(const char* fmt, const std::string& a, const std::string& b = std::string()) {
  if (!NetTrace()) return;
  fprintf(stderr, "[net] ");
  fprintf(stderr, fmt, a.c_str(), b.c_str());
  fputc('\n', stderr);
  fflush(stderr);
}
void PostToCapturedPumpVoid(void* pump, void* task);

namespace {

/* net error codes (net/base/net_error_list.h subset) */
enum {
  kErrFailed = -2,
  kErrAborted = -3,
  kErrTimedOut = -7,
  kErrConnectionFailed = -103,
  kErrNameNotResolved = -105,
  kErrSslProtocolError = -107,
};

int MapWinhttpError(DWORD e) {
  switch (e) {
    case ERROR_WINHTTP_TIMEOUT:
      return kErrTimedOut;
    case ERROR_WINHTTP_CANNOT_CONNECT:
    case ERROR_WINHTTP_CONNECTION_ERROR:
      return kErrConnectionFailed;
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
      return kErrNameNotResolved;
    case ERROR_WINHTTP_SECURE_FAILURE:
      return kErrSslProtocolError;
    case ERROR_WINHTTP_OPERATION_CANCELLED:
      return kErrAborted;
    default:
      return kErrFailed;
  }
}

std::wstring Utf8ToWide(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, 0);
  if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

std::string WideToUtf8(const wchar_t* w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  std::string s(n > 0 ? n - 1 : 0, 0);
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
  return s;
}

/* Two WinHTTP sessions: one with the proxy policy (system settings, a fixed
 * proxy, or direct) and one that always connects directly for loopback
 * hosts (a local dev server must not disappear into a proxy). */
HINTERNET g_net_session = nullptr;
HINTERNET g_net_direct = nullptr;

static HINTERNET OpenSession(const wchar_t* proxy, const wchar_t* bypass,
                             DWORD access, DWORD flags = WINHTTP_FLAG_ASYNC) {
  HINTERNET session =
      WinHttpOpen(Utf8ToWide(g_runtime ? g_runtime->user_agent : "tiny-blink").c_str(),
                  access, proxy, bypass, flags);
  if (!session) return nullptr;
  WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);
  DWORD conns = 8;
  WinHttpSetOption(session, WINHTTP_OPTION_MAX_CONNS_PER_SERVER, &conns,
                   sizeof(conns));
  DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
  WinHttpSetOption(session, WINHTTP_OPTION_DECOMPRESSION, &decompress,
                   sizeof(decompress));
  return session;
}

static bool OpenDirectSession() {
  if (g_net_direct) return true;
  g_net_direct = OpenSession(WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                             WINHTTP_ACCESS_TYPE_NO_PROXY);
  return g_net_direct != nullptr;
}

/* session with the proxy policy; used for synchronous loads */
static HINTERNET OpenSyncSession() {
  const std::string policy = g_runtime ? g_runtime->proxy : "direct";
  HINTERNET session = nullptr;
  if (policy == "direct") {
    session = OpenSession(WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                        WINHTTP_ACCESS_TYPE_NO_PROXY, 0);
  } else if (policy != "system") {
    std::wstring proxy = Utf8ToWide(policy);
    if (proxy.rfind(L"http://", 0) != 0) proxy = L"http://" + proxy;
    session = OpenSession(proxy.c_str(), L"<local>", WINHTTP_ACCESS_TYPE_NAMED_PROXY, 0);
  } else {
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (WinHttpGetIEProxyConfigForCurrentUser(&cfg)) {
      if (cfg.lpszAutoConfigUrl || cfg.fAutoDetect) {
        session = OpenSession(WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, 0);
        if (!session)
          session = OpenSession(WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                              WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, 0);
      } else if (cfg.lpszProxy) {
        std::wstring bypass = cfg.lpszProxyBypass ? cfg.lpszProxyBypass : L"";
        if (!bypass.empty()) bypass += L";";
        bypass += L"<local>";
        session = OpenSession(cfg.lpszProxy, bypass.c_str(),
                            WINHTTP_ACCESS_TYPE_NAMED_PROXY, 0);
      }
      GlobalFree(cfg.lpszProxy);
      GlobalFree(cfg.lpszProxyBypass);
      GlobalFree(cfg.lpszAutoConfigUrl);
    }
  }
  return session;
}

static bool OpenProxySession() {
  if (g_net_session) return true;
  const std::string policy = g_runtime ? g_runtime->proxy : "direct";
  if (policy == "direct") {
    g_net_session = g_net_direct;
  } else if (policy != "system") {
    /* TinyConfig.proxy = "host:port" */
    std::wstring proxy = Utf8ToWide(policy);
    if (proxy.rfind(L"http://", 0) != 0) proxy = L"http://" + proxy;
    g_net_session = OpenSession(proxy.c_str(), L"<local>",
                                WINHTTP_ACCESS_TYPE_NAMED_PROXY);
  } else {
    /* what the user configured for the system (Chrome's system proxy mode) */
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (WinHttpGetIEProxyConfigForCurrentUser(&cfg)) {
      if (cfg.lpszAutoConfigUrl || cfg.fAutoDetect) {
        /* PAC / auto-detect needs Windows 8.1+; older systems fall back to
         * the default (static) configuration */
        g_net_session = OpenSession(WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                    WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY);
        if (!g_net_session)
          g_net_session = OpenSession(WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                      WINHTTP_ACCESS_TYPE_DEFAULT_PROXY);
      } else if (cfg.lpszProxy) {
        std::wstring bypass = cfg.lpszProxyBypass ? cfg.lpszProxyBypass : L"";
        if (!bypass.empty()) bypass += L";";
        bypass += L"<local>";
        g_net_session = OpenSession(cfg.lpszProxy, bypass.c_str(),
                                    WINHTTP_ACCESS_TYPE_NAMED_PROXY);
      }
      GlobalFree(cfg.lpszProxy);
      GlobalFree(cfg.lpszProxyBypass);
      GlobalFree(cfg.lpszAutoConfigUrl);
    }
  }
  if (!g_net_session) g_net_session = g_net_direct;  /* unreachable policy */
  return g_net_session != nullptr;
}

bool NetEnsureSession() {
  if (g_net_session && g_net_direct) return true;
  if (!OpenDirectSession()) return false;
  if (!OpenProxySession()) return false;
  return true;
}

static bool IsLoopback(const std::string& host) {
  return host == "127.0.0.1" || host == "localhost" || host == "[::1]" || host == "::1";
}

/* "Name: value" lines; names are case-insensitive */
static bool HasHeader(const std::string& headers, const char* name) {
  const std::string needle = std::string(name) + ":";
  size_t pos = 0;
  while (pos < headers.size()) {
    size_t eol = headers.find('\n', pos);
    if (eol == std::string::npos) eol = headers.size();
    if (_strnicmp(headers.data() + pos, needle.c_str(), needle.size()) == 0)
      return true;
    pos = eol + 1;
  }
  return false;
}

class NetJob;

/* pump events (home thread) */
struct Ev : public blink::WebTaskRunner::Task {
  NetJob* job;
  explicit Ev(NetJob* j);
  ~Ev() override;
  void run() override;
  virtual void Run() = 0;
};

class NetJob {
 public:
  static const size_t kReadBuf = 65536;

  NetJob(blink::WebURLLoader* loader, blink::WebURLLoaderClient* client,
         std::string url, std::string method, std::string headers,
         std::string body, void* origin_pump, bool stream_body)
      : loader_(loader),
        client_(client),
        url_(std::move(url)),
        method_(std::move(method)),
        headers_(std::move(headers)),
        body_(std::move(body)),
        origin_pump_(origin_pump),
        resp_body_(stream_body ? BodyPipe::Create() : nullptr),
        refs_(1),
        cancelled_(false),
        stream_body_(stream_body) {
    read_buf_.resize(kReadBuf);
  }

  static NetJob* AddRef(NetJob* j) {
    if (j) j->refs_++;
    return j;
  }
  static void Release(NetJob* j) {
    if (j && --j->refs_ == 0) delete j;
  }

  /* ---------------- main thread ---------------- */
  bool Start() {
    if (!NetEnsureSession()) {
      NetLog("session FAIL %s", url_);
      return false;
    }
    if (!OpenRequest()) {
      NetLog("openrequest FAIL %s", url_);
      return false;
    }
    return Send();
  }

  /* register the callback, add the embedder's headers, send the body. Used by
   * the first request and by every redirect hop - one code path. */
  bool Send() {
    if (WinHttpSetStatusCallback(hreq_, &NetJob::OnStatus,
                                WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS, 0) ==
        WINHTTP_INVALID_STATUS_CALLBACK)
      NetLog("SetStatusCallback FAILED gle %s", url_, ToStr_((int)GetLastError()));
    /* request defaults Blink leaves to the embedder: the product UA, the
     * Accept-Language list, a generic Accept and the cookie jar (for THIS hop's
     * URL) */
    std::string all_headers = headers_;
    const std::string ua = g_runtime ? g_runtime->user_agent : "";
    if (!ua.empty() && !HasHeader(all_headers, "User-Agent"))
      all_headers += "User-Agent: " + ua + "\r\n";
    if (!HasHeader(all_headers, "Accept-Language")) {
      std::string langs = g_runtime && !g_runtime->accept_languages.empty()
                              ? g_runtime->accept_languages
                              : services::AcceptLanguages();
      all_headers += "Accept-Language: " + langs + "\r\n";
    }
    if (!HasHeader(all_headers, "Accept"))
      all_headers += "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,"
                     "image/webp,*/*;q=0.8\r\n";
    const std::string cookie = cookies::CookiesForURL(url_);
    if (!cookie.empty() && !HasHeader(all_headers, "Cookie"))
      all_headers += "Cookie: " + cookie + "\r\n";
    if (!all_headers.empty()) {
      std::wstring h = Utf8ToWide(all_headers);
      WinHttpAddRequestHeaders(hreq_, h.c_str(), (DWORD)-1,
                              WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }
    void* body_ptr = body_.empty() ? nullptr : &body_[0];
    AddRef(this); /* in-flight ref, released at HANDLE_CLOSING */
    if (!WinHttpSendRequest(hreq_, WINHTTP_NO_ADDITIONAL_HEADERS, 0, body_ptr,
                           (DWORD)body_.size(), (DWORD)body_.size(),
                           reinterpret_cast<DWORD_PTR>(this))) {
      NetLog("send FAILED synchronously gle %s", url_, ToStr_((int)GetLastError()));
      Release(this);
      return false;
    }
    NetLog("send returned %s", url_);
    return true;
  }

  /* the previous hop's handles (its body was drained): close them before the
   * next request goes out so the connection is free */
  void CloseCurrentHandles() {
    HINTERNET req = hreq_;
    HINTERNET conn = hconn_;
    hreq_ = nullptr;
    hconn_ = nullptr;
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
  }

  void CancelFromMainThread() {
    NetLog("cancel %s", url_);
    cancelled_ = true;
    CloseCurrentHandles();
    if (resp_body_) resp_body_->Abort();
    HINTERNET req = hreq_;
    HINTERNET conn = hconn_;
    hreq_ = nullptr;
    hconn_ = nullptr;
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
  }

  /* ---------------- WinHTTP IO threads ---------------- */
  static VOID CALLBACK OnStatus(HINTERNET h, DWORD_PTR ctx, DWORD status,
                                void* info, DWORD len) {
    NetJob* self = reinterpret_cast<NetJob*>(ctx);
    if (NetTrace()) {
      char b[96];
      _snprintf(b, sizeof(b), "[net] winhttp status %u handle=%p on %s\n", (unsigned)status,
                (void*)h, self ? self->url_.c_str() : "?");
      fputs(b, stderr);
      fflush(stderr);
    }
    switch (status) {
      case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        WinHttpReceiveResponse(h, nullptr);
        break;
      case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        self->OnHeaders(h);
        break;
      case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        self->OnRead(h, len);
        break;
      case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
        WINHTTP_ASYNC_RESULT* r = static_cast<WINHTTP_ASYNC_RESULT*>(info);
        if (!self->cancelled_) {
          DWORD e = r ? r->dwError : 0;
          if (!self->pending_redirect_.empty()) {
            /* the redirect was decided on the headers; a failed body drain
             * (connection reset) must not turn it into a load error */
            std::string next = self->pending_redirect_;
            self->pending_redirect_.clear();
            PostToCapturedPumpVoid(self->origin_pump_,
                                   new RedirectEvent(self, next, self->pending_redirect_status_));
            break;
          }
          PostToCapturedPumpVoid(self->origin_pump_, new FailEvent(self, MapWinhttpError(e)));
        }
        break;
      }
      case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        Release(self);
        break;
      default:
        break;
    }
  }

 private:
  friend struct Ev;
  ~NetJob() {
    if (hconn_) WinHttpCloseHandle(hconn_);
    if (resp_body_) resp_body_->Release();
  }

  bool OpenRequest() {
    GURL g(url_);
    if (!g.is_valid()) return false;
    NetLog("request %s hop %s", url_, ToStr_(redirect_hops_));
    bool secure = g.SchemeIs("https");
    hconn_ = WinHttpConnect(IsLoopback(g.host()) ? g_net_direct : g_net_session,
                            Utf8ToWide(g.host()).c_str(),
                            (INTERNET_PORT)g.EffectiveIntPort(), 0);
    if (!hconn_) {
      NetLog("WinHttpConnect FAILED gle %s", url_, ToStr_((int)GetLastError()));
      return false;
    }
    hreq_ = WinHttpOpenRequest(hconn_, Utf8ToWide(method_).c_str(),
                               Utf8ToWide(g.PathForRequest()).c_str(), nullptr,
                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                               secure ? WINHTTP_FLAG_SECURE : 0);
    if (!hreq_) {
      NetLog("WinHttpOpenRequest FAILED gle %s", url_, ToStr_((int)GetLastError()));
      return false;
    }
    DWORD no_redirect = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(hreq_, WINHTTP_OPTION_DISABLE_FEATURE, &no_redirect,
                     sizeof(no_redirect));
    return true;
  }

  void OnHeaders(HINTERNET h) {
    if (cancelled_) { NetLog("headers(cancelled) %s", url_); return; }
    DWORD status_code = 0, size = sizeof(status_code);
    WinHttpQueryHeaders(h,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_NO_HEADER_INDEX, &status_code, &size, nullptr);

    if (status_code >= 300 && status_code < 400) {
      wchar_t loc[2048];
      DWORD loc_len = sizeof(loc);
      if (WinHttpQueryHeaders(h, WINHTTP_QUERY_LOCATION,
                              WINHTTP_NO_HEADER_INDEX, loc, &loc_len,
                              nullptr)) {
        GURL next = GURL(url_).Resolve(WideToUtf8(loc));
        if (next.is_valid() && redirect_hops_ < 10) {
          redirect_hops_++;
          NetLog("redirect %s -> %s", url_, next.spec());
          /* the body of the 3xx is read to the end BEFORE the next hop goes
           * out: the connection returns to the pool idle. Sending the next
           * request while this handle still owned the keep-alive connection
           * made WinHTTP wait for it forever. */
          pending_redirect_ = next.spec();
          pending_redirect_status_ = status_code;
          StartRead(h);
          return;
        }
      }
      /* no usable Location: fall through, surface the 3xx as final */
    }
    NetLog("response %s status %d", url_, ToStr_((int)status_code));
    PostEngineTask(new RespondEvent(this, status_code, ReadAllHeaders(h)));
    StartRead(h);
  }

  void StartRead(HINTERNET h) {
    if (!WinHttpReadData(h, &read_buf_[0], (DWORD)kReadBuf, nullptr)) {
      DWORD e = GetLastError();
      if (e != ERROR_IO_PENDING && !cancelled_)
        PostEngineTask(new FailEvent(this, MapWinhttpError(e)));
    }
  }

  void OnRead(HINTERNET h, DWORD nread) {
    if (cancelled_) return;
    if (!pending_redirect_.empty()) {
      /* draining a 3xx body: the bytes are not for the page */
      if (nread == 0) {
        std::string next = pending_redirect_;
        pending_redirect_.clear();
        PostEngineTask(new RedirectEvent(this, next, pending_redirect_status_));
        return;
      }
      StartRead(h);
      return;
    }
    if (nread == 0) {
      PostEngineTask(new FinishEvent(this));
      return;
    }
    PostEngineTask(new DataEvent(this, read_buf_.data(), nread));
    StartRead(h);
  }

  std::string ReadAllHeaders(HINTERNET h) {
    DWORD len = 0;
    WinHttpQueryHeaders(h, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                        WINHTTP_NO_HEADER_INDEX, WINHTTP_NO_OUTPUT_BUFFER,
                        &len, nullptr);
    if (len == 0) return std::string();
    std::wstring buf(len / sizeof(wchar_t) + 1, 0);
    if (!WinHttpQueryHeaders(h, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                             WINHTTP_NO_HEADER_INDEX, &buf[0], &len, nullptr))
      return std::string();
    return WideToUtf8(buf.c_str());
  }

  blink::WebURLError MakeError(int reason) {
    blink::WebURLError err;
    err.domain = blink::WebString::fromUTF8("net");
    err.reason = reason;
    err.isCancellation = reason == kErrAborted;
    err.unreachableURL = blink::WebURL(GURL(url_));
    err.localizedDescription = blink::WebString::fromUTF8("network error");
    return err;
  }


  /* ---------------- event types ---------------- */
  struct RespondEvent : Ev {
    int status;
    std::string raw_headers;
    RespondEvent(NetJob* j, int st, const std::string& h)
        : Ev(j), status(st), raw_headers(h) {}
    void Run() override {
      blink::WebURLResponse resp;
      resp.initialize();
      resp.setURL(blink::WebURL(GURL(job->url_)));
      resp.setHTTPStatusCode(status);
      std::string mime;
      bool first = true;
      size_t pos = 0;
      while (pos < raw_headers.size()) {
        size_t eol = raw_headers.find('\n', pos);
        std::string line =
            raw_headers.substr(pos, eol == std::string::npos
                                        ? std::string::npos
                                        : eol - pos);
        pos = eol == std::string::npos ? raw_headers.size() : eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
          line.pop_back();
        if (first) {
          first = false;
          continue; /* status line */
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::string val = line.substr(colon + 1);
        while (!val.empty() && val[0] == ' ') val.erase(0, 1);
        if (key.empty()) continue;
        resp.setHTTPHeaderField(blink::WebString::fromUTF8(key.c_str()),
                                blink::WebString::fromUTF8(val.c_str()));
        if (_stricmp(key.c_str(), "Content-Type") == 0) {
          size_t semi = val.find(';');
          mime = semi == std::string::npos ? val : val.substr(0, semi);
          size_t cs = val.find("charset=");
          if (cs != std::string::npos)
            resp.setTextEncodingName(blink::WebString::fromUTF8(val.c_str() + cs + 8));
        } else if (_stricmp(key.c_str(), "Set-Cookie") == 0) {
          cookies::SetCookieFromResponse(job->url_, val);
        }
      }
      if (!mime.empty())
        resp.setMIMEType(blink::WebString::fromUTF8(mime.c_str()));
      resp.setSecurityStyle(
          GURL(job->url_).SchemeIs("https")
              ? blink::WebURLResponse::SecurityStyleAuthenticated
              : blink::WebURLResponse::SecurityStyleUnknown);
      /* only requests that stream the body (fetch) get the handle: Blink stops
       * forwarding didReceiveData to the client as soon as it sees one */
      job->client_->didReceiveResponse(
          job->loader_, resp,
          job->stream_body_ ? NewBodyHandle(job->resp_body_) : nullptr);
    }
  };

  struct RedirectEvent : Ev {
    std::string next_url;
    int status;
    RedirectEvent(NetJob* j, const std::string& nu, int st)
        : Ev(j), next_url(nu), status(st) {}
    void Run() override {
      GURL next_g(next_url);
      blink::WebURL next_wu(next_g);
      blink::WebURLRequest new_request(next_wu);
      blink::WebURLResponse redirect_resp;
      redirect_resp.initialize();
      redirect_resp.setURL(blink::WebURL(GURL(job->url_)));
      redirect_resp.setHTTPStatusCode(status);
      NetLog("willFollowRedirect: blink answered %s", GURL(new_request.url()).spec());
      job->client_->willFollowRedirect(job->loader_, new_request, redirect_resp);
      NetLog("willFollowRedirect: after %s", GURL(new_request.url()).spec());
      job->url_ = GURL(new_request.url()).spec();
      /* re-issue on the main thread (WinHTTP is thread-safe, handles may be
       * created from any thread); the previous hop's body was drained, so its
       * handles close cleanly right here */
      job->CloseCurrentHandles();
      if (!job->OpenRequest() || !job->Send())
        job->client_->didFail(job->loader_, job->MakeError(kErrFailed));
      
    }
  };

  struct DataEvent : Ev {
    std::string chunk;
    DataEvent(NetJob* j, const char* d, size_t n) : Ev(j), chunk(d, n) {}
    void Run() override {
      if (job->resp_body_) job->resp_body_->Append(chunk.data(), chunk.size());
      job->client_->didReceiveData(job->loader_, chunk.data(),
                                   (int)chunk.size(), (int)chunk.size());
    }
  };

  struct FinishEvent : Ev {
    explicit FinishEvent(NetJob* j) : Ev(j) {}
    void Run() override {
      if (job->resp_body_) job->resp_body_->Close();
      job->client_->didFinishLoading(
          job->loader_, 0.0,
          blink::WebURLLoaderClient::kUnknownEncodedDataLength);
    }
  };

  struct FailEvent : Ev {
    int reason;
    FailEvent(NetJob* j, int r) : Ev(j), reason(r) {}
    void Run() override {
      NetLog("fail %s reason %d", job->url_, ToStr_(reason));
      if (job->resp_body_) job->resp_body_->Abort();
      job->client_->didFail(job->loader_, job->MakeError(reason));
    }
  };

  /* loader/client are public for the event structs */
 public:
  blink::WebURLLoader* loader_;
  blink::WebURLLoaderClient* client_;

 private:
  std::string url_, method_, headers_, body_;
  void* origin_pump_ = nullptr;
  std::string read_buf_;
  HINTERNET hconn_ = nullptr;
  HINTERNET hreq_ = nullptr;
  int redirect_hops_ = 0;
  std::atomic<int> refs_;
  std::atomic<bool> cancelled_;
  BodyPipe* resp_body_;  /* response body stream for fetch() (null unless streamed) */
  bool stream_body_;
  std::string pending_redirect_;  /* set while a 3xx body is being drained */
  int pending_redirect_status_ = 0;
};

Ev::Ev(NetJob* j) : job(NetJob::AddRef(j)) {}
Ev::~Ev() { NetJob::Release(job); }
void Ev::run() {
  if (!job->cancelled_) Run();
}

/* header visitor: concatenates "Key: Value\r\n" */
class HeaderCollector : public blink::WebHTTPHeaderVisitor {
 public:
  std::string out;
  void visitHeader(const blink::WebString& key,
                   const blink::WebString& value) override {
    out += key.utf8();
    out += ": ";
    out += value.utf8();
    out += "\r\n";
  }
};

  /* ------------------------------------------------- synchronous loads
   * Blink asks for synchronous loads for sync XHR. The async job cannot
   * serve them: it completes from a WinHTTP worker thread and needs the host
   * pump to deliver, which a blocked main thread never runs. This path blocks
   * in WinHTTP itself (a private non-async session) and returns the whole
   * response. */
  struct SyncQuery {
    DWORD status;
    std::string status_text;
    std::string raw_headers;
  };

  static bool SyncQueryHeaders(HINTERNET req, SyncQuery* q) {
    q->status = 0;
    DWORD size = sizeof(q->status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &q->status, &size,
                      WINHTTP_NO_HEADER_INDEX);
    wchar_t text[64] = {0};
    DWORD tsize = sizeof(text);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_TEXT, WINHTTP_HEADER_NAME_BY_INDEX,
                          text, &tsize, WINHTTP_NO_HEADER_INDEX))
      q->status_text = WideToUtf8(text);
    size = 0;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                      WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX);
    /* RAW_HEADERS_CRLF comes back as a WIDE (UTF-16) buffer: the old code
     * copied those bytes into a narrow std::string, whose c_str() stopped at
     * the first embedded NUL - so every sync response lost ALL of its
     * headers (Set-Cookie never stored, no Content-Type, no Cache-Control).
     * Convert like the async path (ReadAllHeaders) does. */
    if (size == 0) return true;
    std::wstring raw(size / sizeof(wchar_t) + 1, 0);
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                           WINHTTP_HEADER_NAME_BY_INDEX, &raw[0], &size,
                           WINHTTP_NO_HEADER_INDEX))
      return false;
    q->raw_headers = WideToUtf8(raw.c_str());
    return true;
  }

  static bool SyncReadAll(HINTERNET req, std::string* out) {
    char buf[65536];
    for (;;) {
      DWORD got = 0;
      if (!WinHttpReadData(req, buf, sizeof(buf), &got)) return false;
      if (!got) return true;
      out->append(buf, got);
    }
  }

  static void FillResponse(const GURL& url, const SyncQuery& q, blink::WebURLResponse* resp) {
    resp->initialize();
    resp->setURL(blink::WebURL(url));
    resp->setHTTPStatusCode(static_cast<int>(q.status));
    resp->setHTTPStatusText(blink::WebString::fromUTF8(q.status_text.c_str()));
    std::string mime;
    const std::string& raw = q.raw_headers;
    bool first = true;
    size_t pos = 0;
    while (pos < raw.size()) {
      size_t eol = raw.find('\n', pos);
      std::string line = raw.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
      pos = eol == std::string::npos ? raw.size() : eol + 1;
      while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
      if (first) {
        first = false;
        continue;
      }
      size_t colon = line.find(':');
      if (colon == std::string::npos) continue;
      std::string key = line.substr(0, colon);
      std::string val = line.substr(colon + 1);
      while (!val.empty() && val[0] == ' ') val.erase(0, 1);
      if (key.empty()) continue;
      resp->setHTTPHeaderField(blink::WebString::fromUTF8(key.c_str()),
                              blink::WebString::fromUTF8(val.c_str()));
      if (_stricmp(key.c_str(), "Content-Type") == 0) {
        size_t semi = val.find(';');
        mime = semi == std::string::npos ? val : val.substr(0, semi);
        size_t cs = val.find("charset=");
        if (cs != std::string::npos)
          resp->setTextEncodingName(blink::WebString::fromUTF8(val.c_str() + cs + 8));
      } else if (_stricmp(key.c_str(), "Set-Cookie") == 0) {
        cookies::SetCookieFromResponse(url.spec(), val);
      }
    }
    if (!mime.empty()) resp->setMIMEType(blink::WebString::fromUTF8(mime.c_str()));
    resp->setSecurityStyle(url.SchemeIs("https")
                              ? blink::WebURLResponse::SecurityStyleAuthenticated
                              : blink::WebURLResponse::SecurityStyleUnknown);
  }

  static void SyncFail(const GURL& url, const char* description, blink::WebURLError* error) {
    error->domain = blink::WebString::fromUTF8("tiny");
    error->reason = -1;
    error->unreachableURL = blink::WebURL(url);
    error->localizedDescription = blink::WebString::fromUTF8(description);
  }

}  // namespace

bool NetFetchAsync(blink::WebURLLoader* loader,
                   const blink::WebURLRequest& request,
                   blink::WebURLLoaderClient* client, void** out_job) {
  *out_job = nullptr;
  if (!NetEnsureSession()) return false;
  GURL url = GURL(request.url());
  std::string method = request.httpMethod().utf8();
  HeaderCollector hc;
  request.visitHTTPHeaderFields(&hc);
  std::string body;
  blink::WebHTTPBody http_body = request.httpBody();
  if (!http_body.isNull()) {
    for (size_t i = 0; i < http_body.elementCount(); ++i) {
      blink::WebHTTPBody::Element e;
      if (http_body.elementAt(i, e) &&
          e.type == blink::WebHTTPBody::Element::TypeData)
        body.append(e.data.data(), e.data.size());
    }
  }
  NetJob* job = new NetJob(loader, client, url.spec(), method, hc.out, body, CaptureCurrentPump(),
                           request.useStreamOnResponse());
  if (!job->Start()) {
    NetJob::Release(job);
    return false;
  }
  *out_job = job;
  return true;
}

/* the loader hands the job back here: cancel any in-flight request and drop
 * the reference NetFetchAsync returned */
void NetCancelJob(void* job) {
  if (!job) return;
  NetJob* j = static_cast<NetJob*>(job);
  j->CancelFromMainThread();
  NetJob::Release(j);
}

bool NetFetchSync(const blink::WebURLRequest& request,
                   blink::WebURLResponse* response, blink::WebURLError* error,
                   blink::WebData* data) {
  GURL url = GURL(request.url());
  if (!url.is_valid()) {
    SyncFail(url, "invalid url", error);
    return false;
  }
  std::string method = request.httpMethod().utf8();
  HeaderCollector hc;
  request.visitHTTPHeaderFields(&hc);
  std::string headers = hc.out;
  std::string body;
  blink::WebHTTPBody http_body = request.httpBody();
  if (!http_body.isNull()) {
    for (size_t i = 0; i < http_body.elementCount(); ++i) {
      blink::WebHTTPBody::Element e;
      if (http_body.elementAt(i, e) && e.type == blink::WebHTTPBody::Element::TypeData)
        body.append(e.data.data(), e.data.size());
    }
  }
  bool ok = false;
  for (int hop = 0; hop < 10 && !ok; ++hop) {
    const bool local = IsLoopback(url.host());
    HINTERNET session = local
                            ? OpenSession(WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                          WINHTTP_ACCESS_TYPE_NO_PROXY, 0)
                            : OpenSyncSession();
    if (!session) break;
    HINTERNET connect =
        WinHttpConnect(session,
                       Utf8ToWide(url.host() == "localhost" ? "127.0.0.1" : url.host()).c_str(),
                       static_cast<INTERNET_PORT>(url.EffectiveIntPort()), 0);
    if (!connect) {
      WinHttpCloseHandle(session);
      break;
    }
    HINTERNET req = WinHttpOpenRequest(
        connect, Utf8ToWide(method).c_str(), Utf8ToWide(url.PathForRequest()).c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        url.SchemeIs("https") ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
      WinHttpCloseHandle(connect);
      WinHttpCloseHandle(session);
      break;
    }
    /* follow redirects MANUALLY, like the async job: WinHTTP's silent
     * auto-follow hides the 30x chain, so the final response kept the FIRST
     * url (breaking XHR responseURL) and per-hop Set-Cookie was swallowed by
     * WinHTTP's internal redirect handling */
    DWORD no_redirect = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &no_redirect,
                     sizeof(no_redirect));
    std::string all = headers;
    const std::string ua = g_runtime ? g_runtime->user_agent : "";
    if (!ua.empty() && !HasHeader(all, "User-Agent")) all += "User-Agent: " + ua + "\r\n";
    if (!HasHeader(all, "Accept-Language"))
      all += "Accept-Language: " + (g_runtime && !g_runtime->accept_languages.empty()
                                      ? g_runtime->accept_languages
                                      : services::AcceptLanguages()) + "\r\n";
    if (!HasHeader(all, "Accept"))
      all += "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,image/webp,*/*;q=0.8\r\n";
    const std::string cookie = cookies::CookiesForURL(url.spec());
    if (!cookie.empty() && !HasHeader(all, "Cookie")) all += "Cookie: " + cookie + "\r\n";
    if (!all.empty())
      WinHttpAddRequestHeaders(req, Utf8ToWide(all).c_str(), static_cast<DWORD>(-1),
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    void* body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA : &body[0];
    const BOOL sent = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, body_ptr,
                                      static_cast<DWORD>(body.size()),
                                      static_cast<DWORD>(body.size()), 0);
    if (sent && WinHttpReceiveResponse(req, nullptr)) {
      SyncQuery q;
      if (SyncQueryHeaders(req, &q)) {
        if (q.status >= 300 && q.status < 400) {
          size_t rp = 0;
          while (rp < q.raw_headers.size()) {
            size_t re = q.raw_headers.find('\n', rp);
            std::string rl = q.raw_headers.substr(rp, re == std::string::npos ? std::string::npos : re - rp);
            rp = re == std::string::npos ? q.raw_headers.size() : re + 1;
            while (!rl.empty() && (rl.back() == '\r' || rl.back() == '\n')) rl.pop_back();
            if (rl.size() > 11 && _strnicmp(rl.c_str(), "Set-Cookie:", 11) == 0) {
              std::string cv = rl.substr(11);
              while (!cv.empty() && cv[0] == ' ') cv.erase(0, 1);
              cookies::SetCookieFromResponse(url.spec(), cv);
            }
          }
          wchar_t loc[2048] = {0};
          DWORD lsize = sizeof(loc);
          if (WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                 loc, &lsize, WINHTTP_NO_HEADER_INDEX)) {
            const GURL next = url.Resolve(WideToUtf8(loc));
            if (next.is_valid()) {
              url = next;
              if (q.status != 307 && q.status != 308) {
                method = "GET";
                body.clear();
              }
              WinHttpCloseHandle(req);
              WinHttpCloseHandle(connect);
              WinHttpCloseHandle(session);
              continue;
            }
          }
        } else {
          std::string bytes;
          if (SyncReadAll(req, &bytes)) {
            FillResponse(url, q, response);
            response->setExpectedContentLength(bytes.size());
            data->assign(bytes.data(), bytes.size());
            ok = true;
          }
        }
      }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
  }
  if (!ok) {
    SyncFail(url, "network error", error);
    return false;
  }
  return true;
}

}  // namespace internal
}  // namespace tiny

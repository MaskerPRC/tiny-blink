/* Cookie store implementation (see tiny_cookies.h). */

#include "tiny_cookies.h"

#include <algorithm>
#include <list>
#include <utility>

#include "base/files/file_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "base/synchronization/lock.h"
#include "base/time/time.h"
#include "url/gurl.h"

namespace tiny {
namespace cookies {

namespace {

struct Cookie {
  std::string name;
  std::string value;
  std::string domain;   /* lowercase, no leading dot */
  std::string path;
  base::Time creation;
  base::Time expiry;    /* is_null() => session cookie */
  bool host_only;
  bool secure;
  bool http_only;
};

std::string Trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t");
  if (a == std::string::npos) return std::string();
  size_t b = s.find_last_not_of(" \t");
  return s.substr(a, b - a + 1);
}

bool IsIPAddress(const std::string& host) {
  int dots = 0, digits = 0;
  for (size_t i = 0; i < host.size(); ++i) {
    if (base::IsAsciiDigit(host[i])) {
      ++digits;
    } else if (host[i] == '.') {
      if (!digits) return false;
      ++dots;
      digits = 0;
    } else if (host[i] == ':') {
      return true; /* IPv6 literal */
    } else {
      return false;
    }
  }
  return dots == 3 && digits > 0;
}

/* RFC 6265 5.1.3 */
bool DomainMatch(const std::string& host, const Cookie& c) {
  if (c.host_only) return host == c.domain;
  if (host == c.domain) return true;
  if (IsIPAddress(host)) return false;
  return host.size() > c.domain.size() + 1 &&
         base::EndsWith(host, c.domain, base::CompareCase::SENSITIVE) &&
         host[host.size() - c.domain.size() - 1] == '.';
}

/* RFC 6265 5.1.4 */
bool PathMatch(const std::string& request_path, const std::string& cookie_path) {
  if (request_path == cookie_path) return true;
  if (!base::StartsWith(request_path, cookie_path, base::CompareCase::SENSITIVE))
    return false;
  if (!cookie_path.empty() && cookie_path[cookie_path.size() - 1] == '/')
    return true;
  return request_path.size() > cookie_path.size() &&
         request_path[cookie_path.size()] == '/';
}

std::string DefaultPath(const std::string& path) {
  if (path.empty() || path[0] != '/') return "/";
  if (path == "/") return "/";
  size_t slash = path.rfind('/');
  if (slash == 0) return "/";
  return path.substr(0, slash);
}

/* ---- Set-Cookie date (RFC 6265 5.1.1, tolerant tokenizer) ---- */

const char* kMonths[12] = {"jan", "feb", "mar", "apr", "may", "jun",
                           "jul", "aug", "sep", "oct", "nov", "dec"};

bool ParseTime(const std::string& s, size_t pos, int* h, int* m, int* sec) {
  size_t i = pos;
  int out[3] = {0, 0, 0};
  for (int k = 0; k < 3; ++k) {
    int v = 0, n = 0;
    while (i < s.size() && base::IsAsciiDigit(s[i])) {
      v = v * 10 + (s[i] - '0');
      ++i;
      ++n;
      if (n > 4) return false;
    }
    if (!n) return false;
    out[k] = v;
    if (k < 2) {
      if (i >= s.size() || s[i] != ':') break;
      ++i;
    }
  }
  *h = out[0];
  *m = out[1];
  *sec = out[2];
  return true;
}

bool ParseCookieDate(const std::string& input, base::Time* out) {
  int day = -1, month = -1, year = -1;
  int hour = 0, minute = 0, second = 0;
  bool found_time = false, found_day = false;
  size_t i = 0;
  while (i < input.size()) {
    if (!base::IsAsciiAlpha(input[i]) && !base::IsAsciiDigit(input[i])) {
      ++i;
      continue;
    }
    size_t start = i;
    while (i < input.size() &&
           (base::IsAsciiAlpha(input[i]) || base::IsAsciiDigit(input[i])))
      ++i;
    std::string tok = input.substr(start, i - start);
    if (base::IsAsciiDigit(tok[0])) {
      if (!found_time && i < input.size() && input[i] == ':') {
        found_time = ParseTime(input, start, &hour, &minute, &second);
        while (i < input.size() &&
               (base::IsAsciiDigit(input[i]) || input[i] == ':'))
          ++i;
      } else {
        int number = 0;
        for (size_t k = 0; k < tok.size(); ++k) {
          if (number > 100000) return false;
          number = number * 10 + (tok[k] - '0');
        }
        if (number >= 70 || (found_day && year < 0)) {
          if (year >= 0) return false;
          year = number < 100 ? (number < 70 ? number + 2000 : number + 1900)
                              : number;
        } else if (!found_day) {
          day = number;
          found_day = true;
        } else {
          return false;
        }
      }
    } else {
      std::string low = base::ToLowerASCII(tok.size() > 3 ? tok.substr(0, 3) : tok);
      for (int m = 0; m < 12; ++m) {
        if (low == kMonths[m]) {
          if (month >= 0) return false;
          month = m + 1;
          break;
        }
      }
    }
  }
  if (!found_day || month < 0 || year < 0) return false;
  if (day < 1 || day > 31) return false;
  if (year < 1601 || hour > 23 || minute > 59 || second > 59) return false;
  base::Time::Exploded ex = {0};
  ex.year = year;
  ex.month = month;
  ex.day_of_month = day;
  ex.hour = hour;
  ex.minute = minute;
  ex.second = second;
  *out = base::Time::FromUTCExploded(ex);
  return true;
}

/* tab-separated with %-escaping of tab / CR / LF / '%' inside the value */
std::string Escape(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char ch = (unsigned char)s[i];
    if (ch == '%' || ch == '\n' || ch == '\r' || ch == '\t')
      out += base::StringPrintf("%%%02X", (unsigned)ch);
    else
      out += (char)ch;
  }
  return out;
}

std::string Unescape(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && base::IsHexDigit(s[i + 1]) &&
        base::IsHexDigit(s[i + 2])) {
      int v = base::HexDigitToInt(static_cast<wchar_t>(s[i + 1])) * 16 +
              base::HexDigitToInt(static_cast<wchar_t>(s[i + 2]));
      out += (char)v;
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

/* ---- store ---- */

class Store {
 public:
  static Store* Instance() {
    static Store* store = new Store();
    return store;
  }

  void SetPath(const std::string& utf8_path) {
    base::AutoLock lock(lock_);
    path_ = base::FilePath::FromUTF8Unsafe(utf8_path);
    LoadLocked();
  }

  std::string CookiesForURL(const std::string& url) {
    GURL gurl(url);
    if (!gurl.is_valid() || !gurl.has_host()) return std::string();
    std::string host = gurl.host();
    std::string path = gurl.path().empty() ? "/" : gurl.path();
    bool secure = gurl.SchemeIs("https") || gurl.SchemeIs("wss");
    base::Time now = base::Time::Now();
    base::AutoLock lock(lock_);
    PurgeLocked(now);
    std::vector<const Cookie*> hits;
    for (std::list<Cookie>::const_iterator it = cookies_.begin();
         it != cookies_.end(); ++it) {
      if (it->secure && !secure) continue;
      if (!DomainMatch(host, *it)) continue;
      if (!PathMatch(path, it->path)) continue;
      hits.push_back(&*it);
    }
    std::stable_sort(hits.begin(), hits.end(),
                     [](const Cookie* a, const Cookie* b) {
                       if (a->path.size() != b->path.size())
                         return a->path.size() > b->path.size();
                       return a->creation < b->creation;
                     });
    std::string out;
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i) out += "; ";
      out += hits[i]->name;
      out += '=';
      out += hits[i]->value;
    }
    return out;
  }

  void SetCookieFromResponse(const std::string& url,
                             const std::string& header) {
    GURL gurl(url);
    if (!gurl.is_valid() || !gurl.has_host()) return;
    const std::string host = gurl.host();

    /* name-value-pair, then attributes */
    size_t semi = header.find(';');
    std::string nv = Trim(header.substr(0, semi));
    size_t eq = nv.find('=');
    Cookie c;
    c.host_only = true;
    c.secure = false;
    c.http_only = false;
    if (eq == std::string::npos) {
      c.value = nv;
    } else {
      c.name = Trim(nv.substr(0, eq));
      c.value = Trim(nv.substr(eq + 1));
    }
    if (c.name.empty() && c.value.empty()) return;

    c.domain = host;
    c.path = DefaultPath(gurl.path());
    c.creation = base::Time::Now();

    size_t pos = (semi == std::string::npos) ? header.size() : semi + 1;
    bool has_expiry = false;
    while (pos < header.size()) {
      size_t next = header.find(';', pos);
      std::string attr = Trim(header.substr(
          pos, (next == std::string::npos) ? header.size() - pos : next - pos));
      pos = (next == std::string::npos) ? header.size() : next + 1;
      size_t aeq = attr.find('=');
      std::string an = base::ToLowerASCII(
          Trim(aeq == std::string::npos ? attr : attr.substr(0, aeq)));
      std::string av = Trim(aeq == std::string::npos ? "" : attr.substr(aeq + 1));
      if (an == "domain") {
        std::string d = base::ToLowerASCII(av);
        if (!d.empty() && d[0] == '.') d.erase(0, 1);
        if (d.empty()) continue;
        bool suffix = host == d || (host.size() > d.size() + 1 &&
                                    base::EndsWith(host, d, base::CompareCase::SENSITIVE) &&
                                    host[host.size() - d.size() - 1] == '.');
        if (!suffix || IsIPAddress(host)) return; /* reject the whole cookie */
        c.domain = d;
        c.host_only = false;
      } else if (an == "path") {
        c.path = (!av.empty() && av[0] == '/') ? av : DefaultPath(gurl.path());
      } else if (an == "secure") {
        c.secure = true;
      } else if (an == "httponly") {
        c.http_only = true;
      } else if (an == "max-age") {
        int64_t secs = 0;
        if (base::StringToInt64(av, &secs)) {
          c.expiry = secs <= 0 ? base::Time::UnixEpoch()
                               : base::Time::Now() + base::TimeDelta::FromSeconds(secs);
          has_expiry = true;
        }
      } else if (an == "expires" && !has_expiry) {
        base::Time t;
        if (ParseCookieDate(av, &t)) {
          c.expiry = t;
          has_expiry = true;
        }
      }
    }

    base::AutoLock lock(lock_);
    /* same name + domain + path => replace */
    for (std::list<Cookie>::iterator it = cookies_.begin(); it != cookies_.end(); ++it) {
      if (it->name == c.name && it->domain == c.domain && it->path == c.path &&
          it->host_only == c.host_only) {
        c.creation = it->creation;
        cookies_.erase(it);
        break;
      }
    }
    if (has_expiry && c.expiry <= base::Time::Now()) {
      SaveLocked(); /* deletion */
      return;
    }
    cookies_.push_back(c);
    SaveLocked();
  }

 private:
  void PurgeLocked(const base::Time& now) {
    for (std::list<Cookie>::iterator it = cookies_.begin(); it != cookies_.end();) {
      if (!it->expiry.is_null() && it->expiry <= now)
        it = cookies_.erase(it);
      else
        ++it;
    }
  }

  static std::vector<std::string> TabFields(const std::string& line) {
    std::vector<std::string> f;
    size_t start = 0;
    for (;;) {
      size_t tab = line.find('\t', start);
      if (tab == std::string::npos) {
        f.push_back(line.substr(start));
        return f;
      }
      f.push_back(line.substr(start, tab - start));
      start = tab + 1;
    }
  }

  void LoadLocked() {
    cookies_.clear();
    std::string data;
    if (path_.empty() || !base::ReadFileToString(path_, &data)) return;
    size_t start = 0;
    while (start < data.size()) {
      size_t nl = data.find('\n', start);
      std::string line = data.substr(
          start, (nl == std::string::npos) ? data.size() - start : nl - start);
      start = (nl == std::string::npos) ? data.size() : nl + 1;
      if (!line.empty() && line[line.size() - 1] == '\r')
        line.erase(line.size() - 1);
      bool http_only = false;
      if (base::StartsWith(line, "#HttpOnly_", base::CompareCase::SENSITIVE)) {
        http_only = true;
        line = line.substr(10);
      } else if (!line.empty() && line[0] == '#') {
        continue;
      }
      std::vector<std::string> f = TabFields(line);
      if (f.size() != 7 || f[5].empty()) continue;
      Cookie c;
      c.domain = f[0];
      c.host_only = f[1] == "FALSE";
      c.path = f[2];
      c.secure = f[3] == "TRUE";
      c.http_only = http_only;
      int64_t exp = 0;
      base::StringToInt64(f[4], &exp);
      c.expiry = exp > 0 ? base::Time::FromTimeT((time_t)exp) : base::Time();
      c.name = Unescape(f[5]);
      c.value = Unescape(f[6]);
      c.creation = base::Time::Now();
      if (c.expiry.is_null() || c.expiry > base::Time::Now()) cookies_.push_back(c);
    }
  }

  void SaveLocked() {
    if (path_.empty()) return;
    PurgeLocked(base::Time::Now());
    std::string data;
    for (std::list<Cookie>::const_iterator it = cookies_.begin();
         it != cookies_.end(); ++it) {
      if (it->expiry.is_null()) continue; /* session cookies are not persisted */
      if (it->http_only) data += "#HttpOnly_";
      data += it->domain;
      data += it->host_only ? "\tFALSE" : "\tTRUE";
      data += "\t" + it->path;
      data += it->secure ? "\tTRUE" : "\tFALSE";
      data += "\t" + base::Int64ToString(it->expiry.ToTimeT());
      data += "\t" + Escape(it->name);
      data += "\t" + Escape(it->value);
      data += "\n";
    }
    base::FilePath tmp = path_.AddExtension(FILE_PATH_LITERAL(".tmp"));
    if (base::WriteFile(tmp, data.data(), (int)data.size()) != (int)data.size())
      return;
    base::ReplaceFile(tmp, path_, nullptr);
  }

  Store() {}

  base::Lock lock_;
  base::FilePath path_;
  std::list<Cookie> cookies_;
};

}  // namespace

void SetStoragePath(const std::string& utf8_path) {
  Store::Instance()->SetPath(utf8_path);
}

std::string CookiesForURL(const std::string& url) {
  return Store::Instance()->CookiesForURL(url);
}

void SetCookieFromResponse(const std::string& url, const std::string& line) {
  Store::Instance()->SetCookieFromResponse(url, line);
}

void SetEnabled(bool enabled) { (void)enabled; } /* Blink owns the page setting */
bool Enabled() { return true; }

}  // namespace cookies
}  // namespace tiny

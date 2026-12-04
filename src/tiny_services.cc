/* Platform service objects (see tiny_services.h): file utilities, the
 * IndexedDB stub, the cookie adapter, web storage, data: URLs, localized
 * UI strings and the locale. Clipboard lives in tiny_clipboard.cc, the blob
 * registry in tiny_blob.cc. */

#include "tiny_services.h"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "base/base64.h"
#include "base/files/file_util.h"
#include "base/macros.h"
#include "base/sha1.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "third_party/WebKit/public/platform/WebCookieJar.h"
#include "third_party/WebKit/public/platform/WebFileInfo.h"
#include "third_party/WebKit/public/platform/WebFileUtilities.h"
#include "third_party/WebKit/public/platform/WebScrollbarBehavior.h"
#include "third_party/WebKit/public/platform/WebStorageArea.h"
#include "third_party/WebKit/public/platform/WebStorageNamespace.h"
#include "third_party/WebKit/public/platform/WebVector.h"
#include "third_party/WebKit/public/platform/modules/indexeddb/WebIDBCallbacks.h"
#include "third_party/WebKit/public/platform/modules/indexeddb/WebIDBDatabaseCallbacks.h"
#include "third_party/WebKit/public/platform/modules/indexeddb/WebIDBDatabaseError.h"
#include "third_party/WebKit/public/platform/modules/indexeddb/WebIDBDatabaseException.h"
#include "third_party/WebKit/public/platform/modules/indexeddb/WebIDBFactory.h"
#include "tiny_cookies.h"
#include "url/gurl.h"

#include <windows.h>

namespace tiny {
namespace services {

namespace {

/* ---------------------------------------------------- scrollbar behaviour */

class ScrollbarBehaviorImpl : public blink::WebScrollbarBehavior {};

ScrollbarBehaviorImpl* g_scrollbar_behavior = nullptr;

/* ------------------------------------------------------ file utilities */

blink::WebURL FilePathToUrlFixed(const base::FilePath& fp);

class FileUtilitiesImpl : public blink::WebFileUtilities {
 public:
  bool getFileInfo(const blink::WebString& path, blink::WebFileInfo& result) override {
    base::FilePath fp = base::FilePath::FromUTF16Unsafe(base::string16(path));
    base::File::Info info;
    if (!base::GetFileInfo(fp, &info)) return false;
    result.modificationTime = info.last_modified.ToDoubleT() * 1000.0;
    result.length = info.size;
    result.type = info.is_directory ? blink::WebFileInfo::TypeDirectory
                                    : blink::WebFileInfo::TypeFile;
    result.platformPath = path;
    return true;
  }
  blink::WebString directoryName(const blink::WebString& path) override {
    base::FilePath fp = base::FilePath::FromUTF16Unsafe(base::string16(path));
    return blink::WebString(fp.DirName().AsUTF16Unsafe());
  }
  blink::WebString baseName(const blink::WebString& path) override {
    base::FilePath fp = base::FilePath::FromUTF16Unsafe(base::string16(path));
    return blink::WebString(fp.BaseName().AsUTF16Unsafe());
  }
  bool isDirectory(const blink::WebString& path) override {
    base::FilePath fp = base::FilePath::FromUTF16Unsafe(base::string16(path));
    base::File::Info info;
    return base::GetFileInfo(fp, &info) && info.is_directory;
  }
  blink::WebURL filePathToURL(const blink::WebString& path) override {
    base::FilePath fp = base::FilePath::FromUTF16Unsafe(base::string16(path));
    return FilePathToUrlFixed(fp);
  }
};

/* FilePath -> file:/// URL without //net: GURL understands "file:///C:/x". */
blink::WebURL FilePathToUrlFixed(const base::FilePath& fp) {
  std::string u8 = "file:///" + fp.AsUTF8Unsafe();
  for (size_t i = 0; i < u8.size(); ++i)
    if (u8[i] == '\\') u8[i] = '/';
  return blink::WebURL(GURL(u8));
}

/* ------------------------------------------------------------ IndexedDB */

/* There is no IndexedDB backend in tiny. Every request fails with
 * UnknownError instead of dereferencing the null Platform::idbFactory().
 * Blink hands ownership of the callback objects to the embedder (content
 * wraps them in scoped_ptr), so they are answered once and deleted. */
class IDBFactoryImpl : public blink::WebIDBFactory {
 public:
  void getDatabaseNames(blink::WebIDBCallbacks* callbacks,
                        const blink::WebString&) override {
    blink::WebVector<blink::WebString> names;
    callbacks->onSuccess(names);
    delete callbacks;
  }
  void open(const blink::WebString&, long long, long long,
            blink::WebIDBCallbacks* callbacks,
            blink::WebIDBDatabaseCallbacks* database_callbacks,
            const blink::WebString&) override {
    Fail(callbacks);
    delete database_callbacks;
  }
  void deleteDatabase(const blink::WebString&, blink::WebIDBCallbacks* callbacks,
                      const blink::WebString&) override {
    Fail(callbacks);
  }

 private:
  static void Fail(blink::WebIDBCallbacks* callbacks) {
    callbacks->onError(blink::WebIDBDatabaseError(
        blink::WebIDBDatabaseExceptionUnknownError,
        blink::WebString::fromUTF8("tiny: IndexedDB is not available")));
    delete callbacks;
  }
};

/* --------------------------------------------------------------- cookies */

class CookieJarImpl : public blink::WebCookieJar {
 public:
  void setCookie(const blink::WebURL& url, const blink::WebURL&,
                 const blink::WebString& cookie) override {
    cookies::SetCookieFromResponse(url.string().utf8(), cookie.utf8());
  }
  blink::WebString cookies(const blink::WebURL& url,
                           const blink::WebURL&) override {
    return blink::WebString::fromUTF8(cookies::CookiesForURL(url.string().utf8()));
  }
  blink::WebString cookieRequestHeaderFieldValue(const blink::WebURL& url,
                                                 const blink::WebURL&) override {
    return blink::WebString::fromUTF8(cookies::CookiesForURL(url.string().utf8()));
  }
  bool cookiesEnabled(const blink::WebURL&, const blink::WebURL&) override {
    return true;
  }
};

/* --------------------------------------------------------------- storage */

typedef std::vector<std::pair<base::string16, base::string16> > ItemList;

/* shared by every WebStorageArea of one origin; owned by the namespace */
struct StorageBacking {
  base::FilePath file;   /* empty = memory only */
  bool loaded;
  ItemList items;
  StorageBacking() : loaded(false) {}
};

std::string EscapeComponent(const base::string16& s) {
  std::string u8 = base::UTF16ToUTF8(s);
  std::string out;
  for (size_t i = 0; i < u8.size(); ++i) {
    unsigned char ch = (unsigned char)u8[i];
    if (ch == '%' || ch == '\n' || ch == '\r' || ch == '=')
      out += base::StringPrintf("%%%02X", (unsigned)ch);
    else
      out += (char)ch;
  }
  return out;
}

base::string16 UnescapeComponent(const std::string& s) {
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
  return base::UTF8ToUTF16(out);
}

class StorageAreaImpl : public blink::WebStorageArea {
 public:
  explicit StorageAreaImpl(StorageBacking* backing) : backing_(backing) {
    EnsureLoaded();
  }
  unsigned length() override {
    return static_cast<unsigned>(backing_->items.size());
  }
  blink::WebString key(unsigned index) override {
    if (index >= backing_->items.size()) return blink::WebString();
    return blink::WebString(backing_->items[index].first);
  }
  blink::WebString getItem(const blink::WebString& key) override {
    size_t at = Find(base::string16(key));
    if (at == static_cast<size_t>(-1)) return blink::WebString();
    return blink::WebString(backing_->items[at].second);
  }
  void setItem(const blink::WebString& key, const blink::WebString& value,
               const blink::WebURL&, blink::WebStorageArea::Result& result) override {
    EnsureLoaded();
    size_t at = Find(base::string16(key));
    if (at == static_cast<size_t>(-1)) {
      /* 5 MiB per origin keeps a runaway page from eating RAM forever */
      size_t used = 0;
      for (size_t i = 0; i < backing_->items.size(); ++i)
        used += backing_->items[i].first.size() + backing_->items[i].second.size();
      base::string16 k16(key), v16(value);
      if (used + k16.size() + v16.size() > 5u * 1024 * 1024) {
        result = blink::WebStorageArea::ResultBlockedByQuota;
        return;
      }
      backing_->items.push_back(std::make_pair(k16, v16));
    } else {
      backing_->items[at].second = base::string16(value);
    }
    result = blink::WebStorageArea::ResultOK;
    Save();
  }
  void removeItem(const blink::WebString& key, const blink::WebURL&) override {
    EnsureLoaded();
    size_t at = Find(base::string16(key));
    if (at == static_cast<size_t>(-1)) return;
    backing_->items.erase(backing_->items.begin() + at);
    Save();
  }
  void clear(const blink::WebURL&) override {
    EnsureLoaded();
    if (backing_->items.empty()) return;
    backing_->items.clear();
    Save();
  }
  size_t memoryBytesUsedByCache() const override {
    return 0;
  }

 private:
  size_t Find(const base::string16& key) const {
    for (size_t i = 0; i < backing_->items.size(); ++i)
      if (backing_->items[i].first == key) return i;
    return static_cast<size_t>(-1);
  }
  void EnsureLoaded() {
    if (backing_->loaded) return;
    backing_->loaded = true;
    std::string data;
    if (backing_->file.empty() || !base::ReadFileToString(backing_->file, &data))
      return;
    std::vector<std::string> lines = base::SplitString(
        data, "\n", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
    for (size_t i = 0; i < lines.size(); ++i) {
      size_t eq = lines[i].find('=');
      if (eq == std::string::npos) continue;
      backing_->items.push_back(std::make_pair(
          UnescapeComponent(lines[i].substr(0, eq)),
          UnescapeComponent(lines[i].substr(eq + 1))));
    }
  }
  void Save() {
    if (backing_->file.empty()) return;
    std::string data;
    for (size_t i = 0; i < backing_->items.size(); ++i) {
      data += EscapeComponent(backing_->items[i].first);
      data += '=';
      data += EscapeComponent(backing_->items[i].second);
      data += '\n';
    }
    base::FilePath tmp = backing_->file.AddExtension(FILE_PATH_LITERAL(".tmp"));
    if (base::WriteFile(tmp, data.data(), static_cast<int>(data.size())) ==
        static_cast<int>(data.size()))
      base::ReplaceFile(tmp, backing_->file, nullptr);
  }
  StorageBacking* backing_;
};

class StorageNamespaceImpl : public blink::WebStorageNamespace {
 public:
  explicit StorageNamespaceImpl(const base::FilePath& directory)
      : directory_(directory) {}
  ~StorageNamespaceImpl() {
    for (std::map<base::string16, StorageBacking*>::iterator it = areas_.begin();
         it != areas_.end(); ++it)
      delete it->second;
  }
  blink::WebStorageArea* createStorageArea(const blink::WebString& origin) override {
    base::string16 key(origin);
    std::map<base::string16, StorageBacking*>::iterator it = areas_.find(key);
    if (it == areas_.end()) {
      StorageBacking* backing = new StorageBacking();
      if (!directory_.empty()) {
        std::string raw = base::SHA1HashString(base::UTF16ToUTF8(key));
        std::string name = base::HexEncode(raw.data(), raw.size());
        backing->file = directory_.AppendASCII(name + ".localstorage");
      }
      it = areas_.insert(std::make_pair(key, backing)).first;
    }
    return new StorageAreaImpl(it->second);
  }
  bool isSameNamespace(const blink::WebStorageNamespace& other) const override {
    return this == &other;
  }

 private:
  base::FilePath directory_;
  std::map<base::string16, StorageBacking*> areas_;
};

bool IsToken(const std::string& s) {
  if (s.empty()) return false;
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char ch = static_cast<unsigned char>(s[i]);
    if (ch <= 0x20 || ch >= 0x7F) return false;
    if (std::string("()<>@,;:\\\"/[]?={]").find(s[i]) != std::string::npos)
      return false;
  }
  return true;
}

}  // namespace

blink::WebScrollbarBehavior* ScrollbarBehavior() {
  if (!g_scrollbar_behavior) g_scrollbar_behavior = new ScrollbarBehaviorImpl();
  return g_scrollbar_behavior;
}

blink::WebFileUtilities* FileUtilities() {
  static FileUtilitiesImpl* impl = nullptr;
  if (!impl) impl = new FileUtilitiesImpl();
  return impl;
}

blink::WebIDBFactory* IDBFactory() {
  static IDBFactoryImpl* impl = nullptr;
  if (!impl) impl = new IDBFactoryImpl();
  return impl;
}

blink::WebCookieJar* CookieJar() {
  static CookieJarImpl* impl = nullptr;
  if (!impl) impl = new CookieJarImpl();
  return impl;
}

blink::WebStorageNamespace* LocalStorageNamespace(const base::FilePath& directory) {
  return new StorageNamespaceImpl(directory);
}

blink::WebStorageNamespace* NewSessionStorageNamespace() {
  return new StorageNamespaceImpl(base::FilePath());
}

/* --------------------------------------------------------- data: URLs */

bool ParseDataURL(const blink::WebURL& url, blink::WebString* mimetype,
                  blink::WebString* charset, std::string* body) {
  GURL gurl(url);
  if (!gurl.is_valid() || !gurl.SchemeIs("data")) return false;
  const std::string spec = gurl.spec();
  size_t comma = spec.find(',');
  if (comma == std::string::npos) return false;
  std::string header = spec.substr(5, comma - 5);
  std::string data = spec.substr(comma + 1);

  /* lenient like net::DataURL::Parse: unknown parameters are ignored, an
   * absent or malformed mediatype falls back to text/plain */
  bool is_base64 = false;
  std::string mime, cs;
  std::vector<std::string> parts = base::SplitString(
      header, ";", base::TRIM_WHITESPACE, base::SPLIT_WANT_ALL);
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i == 0) {
      mime = base::ToLowerASCII(parts[i]);
      continue;
    }
    if (!is_base64 && parts[i] == "base64") {
      is_base64 = true;
      continue;
    }
    if (cs.empty() && base::StartsWith(parts[i], "charset=", base::CompareCase::INSENSITIVE_ASCII)) {
      cs = parts[i].substr(8);
      if (!IsToken(cs)) return false;
      continue;
    }
  }
  bool mime_ok = false;
  if (!mime.empty()) {
    const size_t slash = mime.find('/');
    mime_ok = slash != std::string::npos && IsToken(mime.substr(0, slash)) &&
              IsToken(mime.substr(slash + 1));
  }
  if (mime.empty()) {
    mime = "text/plain";
  } else if (!mime_ok) {
    mime = "text/plain";
    cs = "US-ASCII";
  }
  if (cs.empty()) cs = "US-ASCII";

  if (is_base64) {
    std::string compact;
    for (size_t i = 0; i < data.size(); ++i)
      if (data[i] != ' ' && data[i] != '\t' && data[i] != '\r' && data[i] != '\n')
        compact += data[i];
    /* the base64 alphabet has no characters GURL escapes */
    if (!base::Base64Decode(compact, body)) return false;
  } else {
    body->clear();
    for (size_t i = 0; i < data.size(); ++i) {
      if (data[i] == '%' && i + 2 < data.size() && base::IsHexDigit(data[i + 1]) &&
          base::IsHexDigit(data[i + 2])) {
        body->push_back(static_cast<char>(
            base::HexDigitToInt(static_cast<wchar_t>(data[i + 1])) * 16 +
            base::HexDigitToInt(static_cast<wchar_t>(data[i + 2]))));
        i += 2;
      } else {
        body->push_back(data[i]);
      }
    }
  }
  *mimetype = blink::WebString::fromUTF8(mime);
  *charset = blink::WebString::fromUTF8(cs);
  return true;
}

/* ------------------------------------------------- localized UI strings */

namespace {

struct L10n {
  blink::WebLocalizedString::Name name;
  const char* en;
  const char* zh;
};

const L10n kStrings[] = {
#include "gen/tiny_l10n.inc"
};

std::string FormatTemplate(const std::string& tmpl, const std::string& a,
                           const std::string& b) {
  std::string out;
  for (size_t i = 0; i < tmpl.size(); ++i) {
    if (tmpl[i] != '$' || i + 1 >= tmpl.size()) {
      out += tmpl[i];
      continue;
    }
    char c = tmpl[i + 1];
    if (c == '$') {
      out += '$';
    } else if (c == '1' || c == '2') {
      out += (c == '1') ? a : b;
    } else {
      out += '$';
      continue;
    }
    ++i;
  }
  return out;
}

std::string g_locale;

/* "zh-CN", "en-US", ... from the user interface language */
std::string DetectSystemLocale() {
  LANGID lang = GetUserDefaultUILanguage();
  wchar_t name[LOCALE_NAME_MAX_LENGTH] = {0};
  if (LCIDToLocaleName(static_cast<LCID>(lang), name, LOCALE_NAME_MAX_LENGTH, 0) > 1) {
    std::string loc = base::WideToUTF8(name);  /* "zh-CN" / "zh-Hans-CN" */
    return loc;
  }
  return "en-US";
}

}  // namespace

blink::WebString QueryLocalizedString(blink::WebLocalizedString::Name name,
                                      const blink::WebString& a,
                                      const blink::WebString& b) {
  const char* fallback = "";
  for (size_t i = 0; i < sizeof(kStrings) / sizeof(kStrings[0]); ++i) {
    if (kStrings[i].name != name) continue;
    fallback = kStrings[i].en;
    bool chinese = g_locale.size() >= 2 && g_locale[0] == 'z' && g_locale[1] == 'h';
    return blink::WebString::fromUTF8(FormatTemplate(
        chinese ? kStrings[i].zh : kStrings[i].en, a.utf8(), b.utf8()));
  }
  return blink::WebString::fromUTF8(fallback);
}

void SetLocale(const std::string& locale) {
  g_locale = locale.empty() ? DetectSystemLocale() : locale;
}

const std::string& Locale() {
  if (g_locale.empty()) g_locale = DetectSystemLocale();
  return g_locale;
}

std::string AcceptLanguages() {
  const std::string loc = Locale();
  std::string out = loc;
  if (loc.size() > 2) out += "," + loc.substr(0, 2) + ";q=0.9";
  if (loc.substr(0, 2) != "en") out += ",en;q=0.8";
  return out;
}

}  // namespace services
}  // namespace tiny

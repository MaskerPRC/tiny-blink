/* Win32 clipboard behind blink::Platform::clipboard(): plain text
 * (CF_UNICODETEXT) and rich text (the "HTML Format" clipboard format).
 * Without a WebClipboard Blink null-derefs on the first copy/paste in an
 * editable control. */

#include "tiny_services.h"

#include <cstring>
#include <string>

#include "base/macros.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "third_party/WebKit/public/platform/WebClipboard.h"
#include "third_party/WebKit/public/platform/WebImage.h"
#include "third_party/WebKit/public/platform/WebString.h"
#include "third_party/WebKit/public/platform/WebURL.h"
#include "third_party/WebKit/public/platform/WebVector.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "url/gurl.h"

#include <windows.h>

namespace tiny {
namespace services {

namespace {

class ScopedClipboard {
 public:
  ScopedClipboard() : opened_(false) {
    /* Clipboard managers and other apps hold the clipboard for a moment; a
     * failed OpenClipboard is ERROR_ACCESS_DENIED and must be retried
     * (content waits for seconds). Without this every copy silently fails
     * when such a tool is running. */
    for (int i = 0; i < 400 && !opened_; ++i) {
      opened_ = OpenClipboard(nullptr) != FALSE;
      if (!opened_) Sleep(5);
    }
  }
  ~ScopedClipboard() {
    if (opened_) CloseClipboard();
  }
  bool ok() const { return opened_; }

 private:
  bool opened_;
};

UINT HtmlFormat() {
  static const UINT format = RegisterClipboardFormatW(L"HTML Format");
  return format;
}

bool ReadHandle(UINT cf, std::string* out) {
  HANDLE h = GetClipboardData(cf);
  if (!h) return false;
  SIZE_T size = GlobalSize(h);
  const char* p = static_cast<const char*>(GlobalLock(h));
  if (!p || size == 0) {
    if (p) GlobalUnlock(h);
    return false;
  }
  size_t len = strnlen(p, size);
  out->assign(p, len);
  GlobalUnlock(h);
  return true;
}

bool ReadHandleText(UINT cf, base::string16* out) {
  HANDLE h = GetClipboardData(cf);
  if (!h) return false;
  SIZE_T size = GlobalSize(h) / sizeof(base::char16);
  const base::char16* p = static_cast<const base::char16*>(GlobalLock(h));
  if (!p || size == 0) {
    if (p) GlobalUnlock(h);
    return false;
  }
  size_t len = 0;
  while (len < size && p[len]) ++len;
  out->assign(p, len);
  GlobalUnlock(h);
  return true;
}

bool WriteHandle(UINT cf, const void* data, size_t bytes) {
  HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (!h) return false;
  void* p = GlobalLock(h);
  if (!p) {
    GlobalFree(h);
    return false;
  }
  memcpy(p, data, bytes);
  GlobalUnlock(h);
  /* the system owns the handle once SetClipboardData succeeded */
  return SetClipboardData(cf, h) != NULL || (GlobalFree(h), false);
}

bool WriteText(const base::string16& text) {
  return WriteHandle(CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(base::char16));
}

void PatchOffset(std::string* header, const char* label, size_t value) {
  size_t at = header->find(label);
  if (at == std::string::npos) return;
  at += strlen(label);
  std::string num = base::StringPrintf("%010d", static_cast<int>(value));
  header->replace(at, num.size(), num);
}

/* CF_HTML: byte offsets into the whole block, so the header carries
 * fixed-width placeholders that are patched after the layout is known. */
bool WriteHtml(const std::string& html_utf8, const std::string& url) {
  const std::string kPre = "<html><body><!--StartFragment-->";
  const std::string kPost = "<!--EndFragment--></body></html>";
  std::string header =
      "Version:0.9\r\nStartHTML:0000000000\r\nEndHTML:0000000000\r\n"
      "StartFragment:0000000000\r\nEndFragment:0000000000\r\nSourceURL:" +
      url + "\r\n\r\n";
  const size_t start_html = header.size();
  const size_t start_fragment = start_html + kPre.size();
  const size_t end_fragment = start_fragment + html_utf8.size();
  const size_t end_html = end_fragment + kPost.size();
  PatchOffset(&header, "StartHTML:", start_html);
  PatchOffset(&header, "EndHTML:", end_html);
  PatchOffset(&header, "StartFragment:", start_fragment);
  PatchOffset(&header, "EndFragment:", end_fragment);
  return WriteHandle(HtmlFormat(), (header + kPre + html_utf8 + kPost).data(),
                     header.size() + kPre.size() + html_utf8.size() + kPost.size());
}

int ReadOffset(const std::string& all, const char* label) {
  size_t at = all.find(label);
  if (at == std::string::npos) return -1;
  at += strlen(label);
  int value = -1;
  if (!base::StringToInt(all.substr(at, 12).c_str(), &value)) return -1;
  return value;
}

class ClipboardImpl : public blink::WebClipboard {
 public:
  uint64_t sequenceNumber(blink::WebClipboard::Buffer) override {
    return static_cast<uint64_t>(GetClipboardSequenceNumber());
  }

  bool isFormatAvailable(blink::WebClipboard::Format format,
                         blink::WebClipboard::Buffer) override {
    ScopedClipboard sc;
    if (!sc.ok()) {
      return false;
    }
    switch (format) {
      case blink::WebClipboard::FormatPlainText:
        return IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE;
      case blink::WebClipboard::FormatHTML:
        return IsClipboardFormatAvailable(HtmlFormat()) != FALSE;
      default:
        return false;
    }
  }

  blink::WebVector<blink::WebString> readAvailableTypes(
      blink::WebClipboard::Buffer, bool* contains_filenames) override {
    if (contains_filenames) *contains_filenames = false;
    ScopedClipboard sc;
    bool text = sc.ok() && IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE;
    bool html = sc.ok() && IsClipboardFormatAvailable(HtmlFormat()) != FALSE;
    const size_t count = static_cast<size_t>((text ? 1 : 0) + (html ? 1 : 0));
    blink::WebVector<blink::WebString> types(count);
    size_t n = 0;
    if (text) types[n++] = blink::WebString::fromUTF8("text/plain");
    if (html) types[n++] = blink::WebString::fromUTF8("text/html");
    return types;
  }

  blink::WebString readPlainText(blink::WebClipboard::Buffer) override {
    ScopedClipboard sc;
    base::string16 text;
    if (!sc.ok() || !ReadHandleText(CF_UNICODETEXT, &text)) return blink::WebString();
    return blink::WebString(text);
  }

  blink::WebString readHTML(blink::WebClipboard::Buffer, blink::WebURL* page_url,
                            unsigned* fragment_start,
                            unsigned* fragment_end) override {
    if (page_url) *page_url = blink::WebURL();
    if (fragment_start) *fragment_start = 0;
    if (fragment_end) *fragment_end = 0;
    ScopedClipboard sc;
    std::string all;
    if (!sc.ok() || !ReadHandle(HtmlFormat(), &all)) return blink::WebString();
    std::string url;
    size_t url_at = all.find("SourceURL:");
    if (url_at != std::string::npos) {
      size_t eol = all.find_first_of("\r\n", url_at + 10);
      url = all.substr(url_at + 10, (eol == std::string::npos ? all.size() : eol) - url_at - 10);
    }
    int sf = ReadOffset(all, "StartFragment:");
    int ef = ReadOffset(all, "EndFragment:");
    std::string html;
    if (sf >= 0 && ef > sf && static_cast<size_t>(ef) <= all.size()) {
      html = all.substr(static_cast<size_t>(sf), static_cast<size_t>(ef - sf));
    } else {
      int sh = ReadOffset(all, "StartHTML:");
      int eh = ReadOffset(all, "EndHTML:");
      size_t from = (sh > 0 && static_cast<size_t>(sh) < all.size()) ? static_cast<size_t>(sh) : 0;
      size_t to = (eh > 0 && static_cast<size_t>(eh) <= all.size() && static_cast<size_t>(eh) > from)
                      ? static_cast<size_t>(eh)
                      : all.size();
      html = all.substr(from, to - from);
      /* fall back to the fragment markers inside the markup */
      size_t ms = html.find("<!--StartFragment-->");
      size_t me = html.find("<!--EndFragment-->");
      if (ms != std::string::npos && me != std::string::npos && me > ms)
        html = html.substr(ms + 20, me - ms - 20);
    }
    if (page_url) *page_url = blink::WebURL(GURL(url));
    blink::WebString out = blink::WebString::fromUTF8(html);
    if (fragment_start) *fragment_start = 0;
    if (fragment_end) *fragment_end = out.length();
    return out;
  }

  blink::WebData readImage(blink::WebClipboard::Buffer) override {
    return blink::WebData();  /* images need a PNG encoder; not wired */
  }

  blink::WebString readCustomData(blink::WebClipboard::Buffer,
                                  const blink::WebString&) override {
    return blink::WebString();
  }

  void writePlainText(const blink::WebString& plain_text) override {
    ScopedClipboard sc;
    if (!sc.ok()) {
      return;
    }
    EmptyClipboard();
    WriteText(base::string16(plain_text));
  }

  void writeHTML(const blink::WebString& html, const blink::WebURL& url,
                 const blink::WebString& plain_text,
                 bool write_smart_paste) override {
    ScopedClipboard sc;
    if (!sc.ok()) return;
    EmptyClipboard();
    std::string html8 = html.utf8();
    if (html8.empty()) html8 = "<!--StartFragment-->" + plain_text.utf8() + "<!--EndFragment-->";
    WriteHtml(html8, url.isValid() ? url.string().utf8() : std::string());
    WriteText(base::string16(plain_text));
  }

  void writeImage(const blink::WebImage& image, const blink::WebURL&,
                  const blink::WebString&) override {
    SkBitmap bitmap = image.getSkBitmap();
    if (bitmap.width() <= 0 || bitmap.height() <= 0 || !bitmap.getPixels())
      return;
    const int w = bitmap.width(), h = bitmap.height();
    /* CF_DIB: BITMAPINFOHEADER + bottom-up 32bpp BGRX rows */
    std::string dib(sizeof(BITMAPINFOHEADER) + (size_t)w * h * 4, '\0');
    BITMAPINFOHEADER* bi = reinterpret_cast<BITMAPINFOHEADER*>(&dib[0]);
    memset(bi, 0, sizeof(*bi));
    bi->biSize = sizeof(*bi);
    bi->biWidth = w;
    bi->biHeight = h;
    bi->biPlanes = 1;
    bi->biBitCount = 32;
    bi->biCompression = BI_RGB;
    const bool bgra = bitmap.colorType() == kBGRA_8888_SkColorType;
    for (int y = 0; y < h; ++y) {
      const unsigned char* src = static_cast<const unsigned char*>(bitmap.getAddr(0, y));
      unsigned char* dst = reinterpret_cast<unsigned char*>(&dib[sizeof(BITMAPINFOHEADER) + (size_t)(h - 1 - y) * w * 4]);
      for (int x = 0; x < w; ++x) {
        const unsigned char* px = src + x * 4;
        unsigned char c0 = bgra ? px[2] : px[0];  /* R */
        unsigned char c1 = px[1];                 /* G */
        unsigned char c2 = bgra ? px[0] : px[2];  /* B */
        unsigned a = px[3];
        if (a && bitmap.alphaType() == kPremul_SkAlphaType) {
          c0 = static_cast<unsigned char>(std::min<unsigned>(255u, c0 * 255u / a));
          c1 = static_cast<unsigned char>(std::min<unsigned>(255u, c1 * 255u / a));
          c2 = static_cast<unsigned char>(std::min<unsigned>(255u, c2 * 255u / a));
        }
        dst[x * 4 + 0] = c2;
        dst[x * 4 + 1] = c1;
        dst[x * 4 + 2] = c0;
        dst[x * 4 + 3] = 0;
      }
    }
    ScopedClipboard sc;
    if (!sc.ok()) return;
    EmptyClipboard();
    WriteHandle(CF_DIB, dib.data(), dib.size());
  }

  void writeDataObject(const blink::WebDragData&) override {
    /* drag-and-drop out of the page is not wired */
  }
};

ClipboardImpl* g_clipboard = nullptr;

}  // namespace

blink::WebClipboard* Clipboard() {
  if (!g_clipboard) g_clipboard = new ClipboardImpl();
  return g_clipboard;
}

}  // namespace services
}  // namespace tiny

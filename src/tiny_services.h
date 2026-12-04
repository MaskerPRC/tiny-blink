/* Platform service objects: what Chromium's content layer hands to Blink
 * through blink::Platform / blink::WebFrameClient and what Blink cannot run
 * without. Every accessor returns a process-lifetime singleton; Blink never
 * deletes objects it got from the Platform (WebStorageArea is the exception
 * and is allocated per call). All single-threaded on the engine thread
 * except the cookie store (its own lock). */
#ifndef TINY_SERVICES_H_
#define TINY_SERVICES_H_

#include <string>
#include "base/files/file_path.h"
#include "third_party/WebKit/public/platform/WebLocalizedString.h"
#include "third_party/WebKit/public/platform/WebString.h"
#include "third_party/WebKit/public/platform/WebURL.h"

namespace blink {
class WebBlobRegistry;
class WebClipboard;
class WebCookieJar;
class WebFileUtilities;
class WebIDBFactory;
class WebScrollbarBehavior;
class WebStorageNamespace;
}

namespace tiny {
namespace services {

blink::WebScrollbarBehavior* ScrollbarBehavior();  /* Blink: must be non-null */
blink::WebClipboard* Clipboard();                  /* Win32 clipboard */
blink::WebBlobRegistry* BlobRegistry();            /* in-memory blobs */
blink::WebFileUtilities* FileUtilities();
blink::WebIDBFactory* IDBFactory();                /* no backend: fails cleanly */
blink::WebCookieJar* CookieJar();                  /* document.cookie */
/* localStorage: one file per origin under |directory|; sessionStorage is
 * per namespace in memory. */
blink::WebStorageNamespace* LocalStorageNamespace(const base::FilePath& directory);
blink::WebStorageNamespace* NewSessionStorageNamespace();

/* serves blob: URLs for the embedder's URL loader */
bool ReadBlob(const std::string& url, std::string* content_type, std::string* data);

/* data: URLs (content::BlinkPlatformImpl::parseDataURL semantics) */
bool ParseDataURL(const blink::WebURL& url, blink::WebString* mimetype,
                  blink::WebString* charset, std::string* body);

/* UI strings: Chromium's English source text + zh-CN translations, selected
 * by Locale(); `$1`/`$2` are replaced with a/b in call order. */
blink::WebString QueryLocalizedString(blink::WebLocalizedString::Name name,
                                      const blink::WebString& a,
                                      const blink::WebString& b);

void SetLocale(const std::string& locale);   /* "zh-CN"; "" = detect system */
const std::string& Locale();
std::string AcceptLanguages();               /* "zh-CN,zh;q=0.9,en;q=0.8" */

}  // namespace services
}  // namespace tiny

#endif  /* TINY_SERVICES_H_ */

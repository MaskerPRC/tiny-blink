/* Cookie store shared by the WinHTTP loader (request headers / Set-Cookie)
 * and Blink's document.cookie (blink::WebCookieJar). RFC 6265 subset with an
 * optional Netscape-format file for persistence. Thread-safe: the network
 * callbacks arrive on worker threads. */
#ifndef TINY_COOKIES_H_
#define TINY_COOKIES_H_

#include <string>

namespace tiny {
namespace cookies {

/* "" = memory only. Loads the file if it exists, writes it after changes. */
void SetStoragePath(const std::string& utf8_path);

/* "a=1; b=2" for |url|: unexpired cookies whose domain/path/secure rules
 * match, longest path first. */
std::string CookiesForURL(const std::string& url);

/* One Set-Cookie header value (attribute list included). Invalid cookies and
 * cookies for foreign domains are ignored. */
void SetCookieFromResponse(const std::string& url, const std::string& set_cookie_line);

void SetEnabled(bool enabled);
bool Enabled();

}  // namespace cookies
}  // namespace tiny

#endif  /* TINY_COOKIES_H_ */

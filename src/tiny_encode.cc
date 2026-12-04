/* tiny_encode.cc - screenshot encoding for Page.captureScreenshot.
 *
 * Blink's own image encoders (what canvas.toDataURL uses) are part of the
 * platform library we already link; they take a Skia N32 pixel buffer (BGRA on
 * Windows) - exactly what tinyWebViewPaint produces. */
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "platform/graphics/ImageBuffer.h"
#include "wtf/Vector.h"

namespace tiny {
namespace internal {

bool EncodeImage(const unsigned char* bgra, int width, int height, const char* format,
                 double quality, std::string* out) {
  if (!bgra || width <= 0 || height <= 0) return false;
  /* the page paints premultiplied BGRA into the host buffer; PNG keeps the
     alpha channel, so undo the premultiplication and swap to RGBA (the
     encoder writes the bytes it is handed straight into the file rows) */
  std::vector<unsigned char> rgba(static_cast<size_t>(width) * height * 4);
  const size_t pixels = static_cast<size_t>(width) * height;
  for (size_t i = 0; i < pixels; ++i) {
    const unsigned char* s = bgra + i * 4;  /* B, G, R, A */
    unsigned char* d = &rgba[i * 4];        /* R, G, B, A */
    const int a = s[3];
    if (a == 0) {
      d[0] = d[1] = d[2] = d[3] = 0;
      continue;
    }
    d[0] = static_cast<unsigned char>(std::min<int>(255, s[2] * 255 / a));
    d[1] = static_cast<unsigned char>(std::min<int>(255, s[1] * 255 / a));
    d[2] = static_cast<unsigned char>(std::min<int>(255, s[0] * 255 / a));
    d[3] = static_cast<unsigned char>(a);
  }
  blink::ImageDataBuffer buffer(blink::IntSize(width, height), rgba.data());
  WTF::Vector<unsigned char> encoded;
  const bool jpeg = !std::strcmp(format, "jpeg") || !std::strcmp(format, "jpg");
  const double q = quality > 0 ? quality / 100.0 : 0.92;
  const bool ok = jpeg ? buffer.encodeImage("image/jpeg", q, &encoded)
                       : buffer.encodeImage("image/png", quality, &encoded);
  if (!ok || encoded.isEmpty()) return false;
  out->assign(reinterpret_cast<const char*>(encoded.data()), encoded.size());
  return true;
}

}  // namespace internal
}  // namespace tiny

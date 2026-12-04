/* tiny stand-in webview backend (skeleton target).
 *
 * Deterministic animated frame so the window/paint/tick plumbing is fully
 * exercisable before the blink backend lands. All "web" entry points report
 * TINY_ERR_UNSUPPORTED per the API contract.
 */

#include "tiny_internal.h"

#include <cstring>
#include <new>
#include <vector>

namespace tiny {
namespace internal {

class StandInWebView : public WebViewImpl {
 public:
  StandInWebView(int w, int h, const TinyWebViewDelegate* delegate)
      : width_(w), height_(h), delegate_(delegate), tick_(0) {
    frame_.assign((size_t)w * h * 4, 0);
  }
  ~StandInWebView() {}

  void Destroy() override {}

  tiny_status Resize(int w, int h) override {
    if (w <= 0 || h <= 0) return TINY_ERR_INVALID_ARG;
    if (w == width_ && h == height_) return TINY_OK;
    width_ = w;
    height_ = h;
    frame_.assign((size_t)w * h * 4, 0);
    return TINY_OK;
  }

  tiny_status Tick(TinyTickReport* out) override {
    tick_++;
    /* new frame every 4th tick (~anim cadence at a 60Hz pump) */
    bool needs_paint = (tick_ % 4 == 1);
    if (needs_paint) PaintFrame();
    if (out) {
      out->struct_size = sizeof(TinyTickReport);
      out->needs_paint = needs_paint;
      out->loading_state = TINY_LOAD_IDLE;
      out->progress = 0;
    }
    return TINY_OK;
  }

  tiny_status Paint(TinyPaintInfo* io) override {
    int w = io->width < width_ ? io->width : width_;
    int h = io->height < height_ ? io->height : height_;
    for (int y = 0; y < h; ++y)
      memcpy((char*)io->buffer + (size_t)y * io->stride_bytes,
             frame_.data() + (size_t)y * width_ * 4, (size_t)w * 4);
    io->dirty_x = 0;
    io->dirty_y = 0;
    io->dirty_w = w;
    io->dirty_h = h;
    return TINY_OK;
  }

  tiny_status LoadHTML(const char*, const char*) override { return Unsupported(); }
  tiny_status Stop() override { return Unsupported(); }
  tiny_status Reload() override { return Unsupported(); }
  tiny_status RunJS(const char*, char** out) override {
    if (out) *out = nullptr;
    return Unsupported();
  }
  tiny_status Mouse(int, int, int, int, unsigned) override { return Unsupported(); }
  tiny_status Wheel(double, double, int, int, unsigned) override { return Unsupported(); }
  tiny_status Key(int, unsigned, unsigned, unsigned) override { return Unsupported(); }
  tiny_status Focus(int) override { return Unsupported(); }
  tiny_status DevToolsAttach(TinyDevToolsMessageFn, void*) override {
    return Unsupported();
  }
  tiny_status DevToolsDispatch(const char*) override { return Unsupported(); }
  tiny_status DevToolsDetach() override { return Unsupported(); }
  tiny_status LoadURL(const char*) override { return Unsupported(); }
  tiny_status BindFunction(const char*, TinyBoundFn, void*) override {
    return Unsupported();
  }
  tiny_status OpenDevToolsWindow() override { return Unsupported(); }

 private:
  static tiny_status Unsupported() {
    SetError(TINY_ERR_UNSUPPORTED, __FILE__, __LINE__,
             "stand-in backend: wired in tiny_full (blink) target");
    return TINY_ERR_UNSUPPORTED;
  }

  void PaintFrame() {
    /* dark slate with a moving diagonal band */
    const int w = width_, h = height_;
    unsigned char* p = frame_.data();
    const int band = (int)(tick_ % 128);
    for (int y = 0; y < h; ++y) {
      unsigned char* row = p + (size_t)y * w * 4;
      for (int x = 0; x < w; ++x) {
        int d = (x + y) / 8 - band;
        unsigned char v = (d > -8 && d < 8) ? 220 : 46;
        row[x * 4 + 0] = (unsigned char)(v * 0.75f);
        row[x * 4 + 1] = (unsigned char)(v * 0.55f);
        row[x * 4 + 2] = (unsigned char)(v * 0.85f);
        row[x * 4 + 3] = 0xFF;
      }
    }
  }

  int width_, height_;
  std::vector<unsigned char> frame_;  /* BGRA top-down */
  const TinyWebViewDelegate* delegate_;
  unsigned tick_;
};

/* stand-in build: no engine, no remote debugging, scale 1 */
int RemoteDebuggingPort() { return 0; }
double EngineDeviceScale() { return 1.0; }

WebViewImpl* CreateStandInWebView(int w, int h,
                                  const TinyWebViewDelegate* delegate) {
  return new(std::nothrow) StandInWebView(w, h, delegate);
}

}  // namespace internal
}  // namespace tiny

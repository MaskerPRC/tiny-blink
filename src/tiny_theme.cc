/* Form control / scrollbar painting for Blink (see tiny_theme.h). */

#include "tiny_theme.h"

#include <windows.h>

#include "third_party/WebKit/public/platform/WebRect.h"
#include "third_party/WebKit/public/platform/WebSize.h"
#include "third_party/WebKit/public/platform/WebThemeEngine.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/skia/include/core/SkPaint.h"
#include "third_party/skia/include/core/SkPath.h"
#include "third_party/skia/include/core/SkRRect.h"

namespace tiny {

namespace {

typedef blink::WebThemeEngine Engine;

const SkColor kBorder = SkColorSetRGB(0x70, 0x70, 0x70);      /* control border */
const SkColor kBorderHot = SkColorSetRGB(0x00, 0x78, 0xD7);  /* focused border */
const SkColor kBtnFace = SkColorSetRGB(0xDD, 0xDD, 0xDD);
const SkColor kBtnHover = SkColorSetRGB(0xE5, 0xE5, 0xE5);
const SkColor kBtnPressed = SkColorSetRGB(0xC8, 0xC8, 0xC8);
const SkColor kBtnDisabled = SkColorSetRGB(0xED, 0xED, 0xED);
const SkColor kTrack = SkColorSetRGB(0xF1, 0xF1, 0xF1);
const SkColor kThumb = SkColorSetRGB(0xC1, 0xC1, 0xC1);
const SkColor kThumbHover = SkColorSetRGB(0xA8, 0xA8, 0xA8);
const SkColor kThumbPressed = SkColorSetRGB(0x78, 0x78, 0x78);
const SkColor kArrow = SkColorSetRGB(0x4C, 0x4C, 0x4C);
const SkColor kMark = SkColorSetRGB(0x1E, 0x1E, 0x1E);
const SkColor kMarkDisabled = SkColorSetRGB(0xA0, 0xA0, 0xA0);
const SkColor kProgressTrack = SkColorSetRGB(0xDE, 0xDE, 0xDE);

SkColor SystemHighlight() {
  const COLORREF c = GetSysColor(COLOR_HIGHLIGHT);
  return SkColorSetRGB(GetRValue(c), GetGValue(c), GetBValue(c));
}

void Fill(SkCanvas* canvas, const SkRect& r, SkColor color) {
  SkPaint p;
  p.setColor(color);
  p.setAntiAlias(true);
  canvas->drawRect(r, p);
}

void FillRound(SkCanvas* canvas, const SkRect& r, SkScalar radius, SkColor color) {
  SkRRect rr;
  rr.setRectXY(r, radius, radius);
  SkPaint p;
  p.setColor(color);
  p.setAntiAlias(true);
  canvas->drawRRect(rr, p);
}

void StrokeRound(SkCanvas* canvas, const SkRect& r, SkScalar radius, SkColor color,
                 SkScalar width) {
  SkRRect rr;
  rr.setRectXY(r, radius, radius);
  SkPaint p;
  p.setColor(color);
  p.setAntiAlias(true);
  p.setStyle(SkPaint::kStroke_Style);
  p.setStrokeWidth(width);
  canvas->drawRRect(rr, p);
}

/* inward 0.5 px so a 1px hairline lands on whole pixels at scale 1 */
SkRect Inset(const blink::WebRect& r, SkScalar d) {
  return SkRect::MakeXYWH(r.x + d, r.y + d, r.width - 2 * d, r.height - 2 * d);
}

/* small solid triangle */
void Triangle(SkCanvas* canvas, SkScalar x0, SkScalar y0, SkScalar x1, SkScalar y1,
              SkScalar x2, SkScalar y2, SkColor color) {
  SkPath path;
  path.moveTo(x0, y0);
  path.lineTo(x1, y1);
  path.lineTo(x2, y2);
  path.close();
  SkPaint p;
  p.setColor(color);
  p.setAntiAlias(true);
  canvas->drawPath(path, p);
}

/* a check mark inside `r` */
void CheckMark(SkCanvas* canvas, const SkRect& r, SkColor color) {
  const SkScalar x = r.centerX(), y = r.centerY();
  SkPath path;
  path.moveTo(x - 3.5f, y + 0.2f);
  path.lineTo(x - 1.0f, y + 2.7f);
  path.lineTo(x + 3.6f, y - 2.8f);
  SkPaint p;
  p.setColor(color);
  p.setAntiAlias(true);
  p.setStyle(SkPaint::kStroke_Style);
  p.setStrokeWidth(1.6f);
  p.setStrokeCap(SkPaint::kRound_Cap);
  p.setStrokeJoin(SkPaint::kRound_Join);
  canvas->drawPath(path, p);
}

/* arrow pointing up inside (cx, cy) with half-size `s` */
void Arrow(SkCanvas* canvas, SkScalar cx, SkScalar cy, SkScalar s, bool up,
           SkColor color) {
  const SkScalar dir = up ? -1.0f : 1.0f;
  Triangle(canvas, cx - s, cy + dir * s * 0.6f, cx + s, cy + dir * s * 0.6f, cx,
           cy - dir * s * 0.6f, color);
}

void PaintScrollbarTrack(SkCanvas* canvas, const blink::WebRect& rect) {
  Fill(canvas, SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height), kTrack);
}

void PaintScrollbarThumb(SkCanvas* canvas, const blink::WebRect& rect,
                         Engine::State state) {
  /* slim thumb with square ends along the scroll axis */
  const bool vertical = rect.height >= rect.width;
  const SkScalar margin = 3.0f;
  SkRect r = SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height);
  if (vertical) {
    r.inset(margin, 0);
    r.fTop += 1.5f;
    r.fBottom -= 1.5f;
  } else {
    r.inset(0, margin);
    r.fLeft += 1.5f;
    r.fRight -= 1.5f;
  }
  SkColor color = kThumb;
  if (state == Engine::StatePressed)
    color = kThumbPressed;
  else if (state == Engine::StateHover)
    color = kThumbHover;
  if (r.width() <= 0 || r.height() <= 0) return;
  FillRound(canvas, r, 2.0f, color);
}

void PaintCheckbox(SkCanvas* canvas, const blink::WebRect& rect,
                   Engine::State state, const Engine::ExtraParams* extra) {
  const bool disabled = state == Engine::StateDisabled;
  const SkRect r = Inset(rect, 0.5f);
  SkColor face = SK_ColorWHITE;
  if (disabled)
    face = kTrack;
  else if (state == Engine::StatePressed)
    face = kBtnPressed;
  FillRound(canvas, r, 2.0f, face);
  StrokeRound(canvas, r, 2.0f, state == Engine::StateFocused ? kBorderHot : kBorder, 1.0f);
  const SkColor mark = disabled ? kMarkDisabled : kMark;
  if (extra && extra->button.indeterminate) {
    SkRect bar = r;
    bar.inset(2.5f, 2.5f);
    Fill(canvas, bar, mark);
  } else if (extra && extra->button.checked) {
    CheckMark(canvas, r, mark);
  }
}

void PaintRadio(SkCanvas* canvas, const blink::WebRect& rect,
                Engine::State state, const Engine::ExtraParams* extra) {
  const bool disabled = state == Engine::StateDisabled;
  const SkRect r = Inset(rect, 0.5f);
  SkColor face = SK_ColorWHITE;
  if (disabled)
    face = kTrack;
  else if (state == Engine::StatePressed)
    face = kBtnPressed;
  FillRound(canvas, r, r.width() / 2.0f, face);
  StrokeRound(canvas, r, r.width() / 2.0f,
              state == Engine::StateFocused ? kBorderHot : kBorder, 1.0f);
  if (extra && extra->button.checked) {
    SkRect dot = r;
    dot.inset(3.5f, 3.5f);
    FillRound(canvas, dot, dot.width() / 2.0f, disabled ? kMarkDisabled : kMark);
  }
}

void PaintButton(SkCanvas* canvas, const blink::WebRect& rect,
                 Engine::State state, const Engine::ExtraParams* extra) {
  SkColor face = kBtnFace;
  if (state == Engine::StateDisabled)
    face = kBtnDisabled;
  else if (state == Engine::StatePressed)
    face = kBtnPressed;
  else if (state == Engine::StateHover)
    face = kBtnHover;
  const SkRect r = Inset(rect, 0.5f);
  FillRound(canvas, r, 3.0f, face);
  const bool has_border = !extra || extra->button.hasBorder;
  const bool is_default = extra && extra->button.isDefault;
  if (has_border) {
    StrokeRound(canvas, r, 3.0f,
                state == Engine::StateFocused ? kBorderHot : kBorder,
                is_default ? 2.0f : 1.0f);
  }
}

void PaintTextField(SkCanvas* canvas, const blink::WebRect& rect,
                    Engine::State state, const Engine::ExtraParams* extra) {
  const SkRect r = Inset(rect, 0.5f);
  SkColor face = SK_ColorWHITE;
  if (extra && extra->textField.backgroundColor) face = extra->textField.backgroundColor;
  if (state == Engine::StateDisabled) face = kTrack;
  if (state == Engine::StateReadonly) face = kBtnFace;
  Fill(canvas, r, face);
  StrokeRound(canvas, r, 0.0f, state == Engine::StateFocused ? kBorderHot : kBorder, 1.0f);
}

void PaintMenuList(SkCanvas* canvas, const blink::WebRect& rect,
                   Engine::State state, const Engine::ExtraParams* extra) {
  const bool disabled = state == Engine::StateDisabled;
  const SkRect r = Inset(rect, 0.5f);
  SkColor face = extra && extra->menuList.backgroundColor
                     ? extra->menuList.backgroundColor
                     : (disabled ? kBtnDisabled
                                 : state == Engine::StatePressed ? kBtnPressed
                                                                 : state == Engine::StateHover ? kBtnHover
                                                                                               : SK_ColorWHITE);
  Fill(canvas, r, face);
  if (!extra || extra->menuList.hasBorder)
    StrokeRound(canvas, r, 0.0f, state == Engine::StateFocused ? kBorderHot : kBorder, 1.0f);
  if (extra && extra->menuList.arrowSize > 0) {
    const SkScalar s = extra->menuList.arrowSize / 2.0f;
    SkColor color = extra->menuList.arrowColor ? extra->menuList.arrowColor : kArrow;
    if (disabled) color = kMarkDisabled;
    Triangle(canvas, r.centerX() - s, r.centerY() - s * 0.5f,
             r.centerX() + s, r.centerY() - s * 0.5f, r.centerX(),
             r.centerY() + s * 0.6f, color);
  }
}

void PaintSliderTrack(SkCanvas* canvas, const blink::WebRect& rect,
                      const Engine::ExtraParams* extra) {
  const bool vertical = extra && extra->slider.vertical;
  SkRect r = SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height);
  if (vertical)
    r.inset(r.width() / 2.0f - 2.0f, 0);
  else
    r.inset(0, r.height() / 2.0f - 2.0f);
  FillRound(canvas, r, 2.0f, kThumb);
}

void PaintSliderThumb(SkCanvas* canvas, const blink::WebRect& rect,
                      Engine::State state, const Engine::ExtraParams* extra) {
  const SkRect r = Inset(rect, 1.0f);
  SkColor face = state == Engine::StateDisabled ? kBtnDisabled
                                                : state == Engine::StatePressed ? kBtnPressed
                                                                                : kBtnFace;
  FillRound(canvas, r, r.width() / 2.0f, face);
  StrokeRound(canvas, r, r.width() / 2.0f, kBorder, 1.0f);
  if (extra && extra->slider.inDrag) {
    SkRect dot = r;
    dot.inset(r.width() / 2.0f - 3.0f, r.height() / 2.0f - 3.0f);
    FillRound(canvas, dot, dot.width() / 2.0f, kBorder);
  }
}

void PaintInnerSpin(SkCanvas* canvas, const blink::WebRect& rect,
                    Engine::State state, const Engine::ExtraParams* extra) {
  const SkRect r = SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height);
  const bool disabled = state == Engine::StateDisabled;
  const bool active = state == Engine::StateHover || state == Engine::StatePressed;
  if (active)
    Fill(canvas, r, kBtnHover);
  SkRect line = r;
  line.fTop = r.centerY() - 0.5f;
  line.fBottom = line.fTop + 1.0f;
  Fill(canvas, line, kBorder);
  const SkColor color = disabled ? kMarkDisabled : kArrow;
  const SkScalar s0 = 3.0f, s1 = 3.6f;
  Arrow(canvas, r.centerX(), r.top() + r.height() * 0.25f,
        active && extra && extra->innerSpin.spinUp ? s1 : s0, true, color);
  Arrow(canvas, r.centerX(), r.top() + r.height() * 0.75f,
        active && extra && !extra->innerSpin.spinUp ? s1 : s0, false, color);
}

void PaintProgressBar(SkCanvas* canvas, const blink::WebRect& rect,
                      const Engine::ExtraParams* extra) {
  const SkRect r = Inset(rect, 0.5f);
  FillRound(canvas, r, 3.0f, kProgressTrack);
  if (extra && extra->progressBar.determinate && extra->progressBar.valueRectWidth > 0) {
    SkRect v = SkRect::MakeXYWH(extra->progressBar.valueRectX, extra->progressBar.valueRectY,
                                extra->progressBar.valueRectWidth,
                                extra->progressBar.valueRectHeight);
    if (v.height() > 2) v.inset(1, 1);
    FillRound(canvas, v, 2.0f, SystemHighlight());
  }
}

class ThemeEngineImpl : public Engine {
 public:
  blink::WebSize getSize(Part part) override {
    switch (part) {
      case PartScrollbarDownArrow:
      case PartScrollbarUpArrow:
      case PartScrollbarVerticalThumb:
      case PartScrollbarVerticalTrack:
        return blink::WebSize(ScrollBarWidth(), ScrollBarWidth());
      case PartScrollbarLeftArrow:
      case PartScrollbarRightArrow:
      case PartScrollbarHorizontalThumb:
      case PartScrollbarHorizontalTrack:
        return blink::WebSize(ScrollBarWidth(), ScrollBarWidth());
      case PartCheckbox:
      case PartRadio:
        return blink::WebSize(13, 13);
      case PartSliderThumb:
        return blink::WebSize(15, 15);
      case PartInnerSpinButton:
        return blink::WebSize(15, 0);
      default:
        return blink::WebSize();
    }
  }

  void paint(blink::WebCanvas* canvas, Part part, State state,
             const blink::WebRect& rect, const ExtraParams* extra) override {
    if (!canvas || rect.width <= 0 || rect.height <= 0) return;
    canvas->save();
    canvas->clipRect(SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height));
    switch (part) {
      case PartScrollbarVerticalTrack:
      case PartScrollbarHorizontalTrack:
      case PartScrollbarCorner:
        PaintScrollbarTrack(canvas, rect);
        break;
      case PartScrollbarVerticalThumb:
      case PartScrollbarHorizontalThumb:
        PaintScrollbarThumb(canvas, rect, state);
        break;
      case PartScrollbarUpArrow:
      case PartScrollbarDownArrow:
      case PartScrollbarLeftArrow:
      case PartScrollbarRightArrow: {
        /* Chrome M49 NativeThemeAura::PaintArrowButton (ui/native_theme/
         * native_theme_aura.cc) paints the whole button: the background
         * first, the glyph over it. Drawing only the glyph left the rest of
         * the button showing whatever the target buffer held - solid blocks
         * of stale pixels in a freshly allocated one. */
        Fill(canvas, SkRect::MakeXYWH(rect.x, rect.y, rect.width, rect.height),
             state == Engine::StatePressed ? SkColorSetRGB(0x78, 0x78, 0x78)
             : state == Engine::StateHover ? SkColorSetRGB(0xD2, 0xD2, 0xD2)
                                           : kTrack);
        const bool up = part == PartScrollbarUpArrow;
        const SkColor glyph = state == Engine::StateDisabled ? kMarkDisabled : kArrow;
        if (up || part == PartScrollbarDownArrow) {
          Arrow(canvas, rect.x + rect.width / 2.0f, rect.y + rect.height / 2.0f,
                4.0f, up, glyph);
        } else {
          const bool left = part == PartScrollbarLeftArrow;
          const SkScalar cx = rect.x + rect.width / 2.0f, cy = rect.y + rect.height / 2.0f;
          Triangle(canvas, cx + (left ? 2.4f : -2.4f), cy - 4.0f, cx + (left ? 2.4f : -2.4f),
                   cy + 4.0f, cx + (left ? -2.4f : 2.4f), cy, glyph);
        }
        break;
      }
      case PartCheckbox:
        PaintCheckbox(canvas, rect, state, extra);
        break;
      case PartRadio:
        PaintRadio(canvas, rect, state, extra);
        break;
      case PartButton:
        PaintButton(canvas, rect, state, extra);
        break;
      case PartTextField:
        PaintTextField(canvas, rect, state, extra);
        break;
      case PartMenuList:
        PaintMenuList(canvas, rect, state, extra);
        break;
      case PartSliderTrack:
        PaintSliderTrack(canvas, rect, extra);
        break;
      case PartSliderThumb:
        PaintSliderThumb(canvas, rect, state, extra);
        break;
      case PartInnerSpinButton:
        PaintInnerSpin(canvas, rect, state, extra);
        break;
      case PartProgressBar:
        PaintProgressBar(canvas, rect, extra);
        break;
    }
    canvas->restore();
  }

 private:
  static int ScrollBarWidth() {
    static int width = 0;
    if (!width) {
      width = GetSystemMetrics(SM_CXVSCROLL);
      if (width <= 0) width = 17;
    }
    return width;
  }
};

ThemeEngineImpl* g_theme = nullptr;

}  // namespace

blink::WebThemeEngine* ThemeEngine() {
  if (!g_theme) g_theme = new ThemeEngineImpl();
  return g_theme;
}

}  // namespace tiny

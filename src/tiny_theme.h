/* Native-look painting for Blink's form controls and scrollbars.
 *
 * Windows uses LayoutThemeWin, whose ThemePainterDefault delegates every
 * control (checkbox, radio, button, text field, <select>, slider, spin
 * buttons, progress, scrollbar track/thumb/arrows) to
 * blink::Platform::themeEngine()->paint(). The blink::WebThemeEngine
 * defaults draw NOTHING, so without this module those controls are blank
 * white rectangles and scrollbars have no thumb.
 *
 * Chrome answers with ui::NativeTheme (Aura look, Skia-drawn). tiny draws
 * the same flat style itself with Skia primitives: no //ui dependency, no
 * GDI interop, resolution independent (Blink already scales the canvas by
 * the device scale factor). */
#ifndef TINY_THEME_H_
#define TINY_THEME_H_

namespace blink {
class WebThemeEngine;
}

namespace tiny {

/* process-lifetime singleton */
blink::WebThemeEngine* ThemeEngine();

}  // namespace tiny

#endif  /* TINY_THEME_H_ */

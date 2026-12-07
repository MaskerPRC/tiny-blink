/* tiny_e2e - core tests: environment, CSS layout, fonts, native controls,
 * scrolling, keyboard, mouse, IME, dialogs, console. */

#include "e2e.h"

using namespace E2E;


/* ------------------------------------------------------------- environment */

E2E_TEST(environment) {
  View v(800, 600, 1.0, nullptr);
  CHECK(SetHtml(&v, "<p>hello</p>"), "page loads");
  CHECK_EQ(Js(&v, "navigator.userAgent"),
           "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
           "(KHTML, like Gecko) Chrome/49.0.2623.112 Safari/537.36");
  const std::string lang = Js(&v, "navigator.language");
  CHECK(lang.size() >= 2 && islower(lang[0]) && islower(lang[1]), "navigator.language is a BCP 47 tag");
  CHECK(JsBool(&v, "navigator.languages.length>=1 && navigator.languages[0]===navigator.language"),
        "navigator.languages starts with navigator.language");
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  CHECK_EQ(Js(&v, "navigator.hardwareConcurrency"), ToStr((int)si.dwNumberOfProcessors));
  CHECK(JsNum(&v, "screen.width") >= 1024 && JsNum(&v, "screen.height") >= 768,
        "window.screen has real dimensions");
  CHECK(JsNum(&v, "screen.availWidth") > 0 && JsNum(&v, "screen.availHeight") > 0,
        "window.screen.avail* is set");
  CHECK_EQ(Js(&v, "devicePixelRatio"), "1");
  CHECK_EQ(Js(&v, "innerWidth"), "800");
  CHECK_EQ(Js(&v, "innerHeight"), "600");
  CHECK_EQ(Js(&v, "document.compatMode"), "CSS1Compat");
  CHECK_EQ(Js(&v, "document.characterSet"), "UTF-8");
  CHECK(JsBool(&v, "['Promise','Map','Set','WeakMap','Symbol','fetch','Proxy','Reflect'].every(function(n){return typeof window[n]==='function'||typeof window[n]==='object';})"),
        "ES2015 + fetch built-ins exist");
  CHECK_EQ(Js(&v, "typeof MutationObserver"), "function");
  CHECK(JsBool(&v, "typeof document.body.animate==='function'"), "Web Animations (Element.animate) exists");
  CHECK(JsBool(&v, "document.createElement('canvas').getContext('2d')!==null"), "2D canvas context");
  /* clock: monotonic time moves */
  const double t0 = JsNum(&v, "performance.now()");
  Pump(120);
  const double t1 = JsNum(&v, "performance.now()");
  CHECK(t1 - t0 > 80 && t1 - t0 < 1000, "performance.now() advances with wall time");
  {
    TIME_ZONE_INFORMATION tz;
    const DWORD id = GetTimeZoneInformation(&tz);
    /* JS: UTC - local time in minutes == Windows Bias (+ DST bias) */
    const int offset_min = static_cast<int>(
        id == TIME_ZONE_ID_DAYLIGHT ? tz.Bias + tz.DaylightBias : tz.Bias);
    CHECK_EQ(Js(&v, "new Date(2016, 0, 15).getTimezoneOffset()"), ToStr(offset_min));
    const double now = JsNum(&v, "Date.now()/1000");
    CHECK(fabs(now - static_cast<double>(time(nullptr))) < 5.0, "Date.now() is real time");
  }
  CHECK_EQ(Js(&v, "document.visibilityState"), "visible");
  CHECK_EQ(Js(&v, "document.hasFocus()"), "true");
}

/* ------------------------------------------------------------------ layout */

E2E_TEST(css_layout) {
  View v(800, 600, 1.0, nullptr);
  SetHtml(&v,
      "<div id=a class=blk></div><div id=b class=blk></div>"
      "<div id=abs></div><div id=rel></div><div id=fx></div>"
      "<div class=fl></div><div class=fl></div><div style='clear:both'></div>"
      "<div id=flex><div></div><div></div><div></div></div>"
      "<div id=tbl><div></div><div></div></div>"
      "<span class=ib></span><span class=ib></span><br>"
      "<div id=px style='position:absolute;left:400px;top:0;width:300px'>"
      "<div id=grad></div><div id=rad></div><div id=shadow></div><div id=op></div></div>"
      "<div id=tr></div><div id=ov><div style='height:60px;background:#000'></div></div>"
      "<div id=z1></div><div id=z2></div>"
      "<div class=em id=em>a</div><div class=rem id=rem>a</div><div id=vw></div>"
      "<div id=mq>q</div><div id=hover>h</div><div id=pad style='padding:4px 8px;margin:3px;border:2px solid #000'>p</div>"
      "<div id=lh style='line-height:24px'>x</div>",
      ".blk{width:100px;height:30px;background:#080}"
      "#abs{position:absolute;left:100px;top:50px;width:40px;height:30px;background:#c00}"
      "#rel{position:relative;left:10px;top:5px;width:20px;height:20px;background:#00c}"
      "#fx{position:fixed;right:0;bottom:0;width:30px;height:20px;background:#f80}"
      ".fl{float:left;width:50px;height:20px;background:#08f}"
      "#flex{display:flex;width:300px;height:40px}#flex>div{flex:1;background:#333}"
      "#tbl{display:table;width:200px;height:12px}#tbl>div{display:table-cell;width:50%;background:#444}"
      ".ib{display:inline-block;width:40px;height:30px;background:#0a0}"
      "#grad{width:100px;height:20px;background:linear-gradient(to right,#000,#fff)}"
      "#rad{width:60px;height:60px;border-radius:50%;background:#0a0}"
      "#shadow{width:40px;height:40px;background:#fff;box-shadow:0 0 0 4px #f80}"
      "#op{width:20px;height:20px;background:#000;opacity:0.5}"
      "#tr{width:40px;height:20px;background:#000;transform:rotate(90deg)}"
      "#ov{width:50px;height:10px;overflow:hidden;border:1px solid #000}"
      "#z1{position:absolute;left:600px;top:500px;width:30px;height:30px;background:#f00;z-index:1}"
      "#z2{position:absolute;left:615px;top:500px;width:30px;height:30px;background:#00f;z-index:2}"
      ".em{font-size:2em}.rem{font-size:1.5rem}#vw{width:50vw;height:4px}"
      "@media (min-width:500px){#mq{color:rgb(1, 2, 3)}}#hover:hover{color:rgb(9, 9, 9)}"
      "#lh{font-size:10px}");
  R r;
  CHECK(GetRect(&v, "#a", &r) && r.x == 0 && r.y == 0 && r.w == 100 && r.h == 30, "first block at (0,0) 100x30");
  CHECK(GetRect(&v, "#b", &r) && r.y == 30, "second block stacks below the first");
  CHECK(GetRect(&v, "#abs", &r) && r.x == 100 && r.y == 50 && r.w == 40 && r.h == 30, "position:absolute left/top");
  CHECK(GetRect(&v, "#rel", &r) && r.x == 10 && r.y == 60 + 5, "position:relative offsets from the static position");
  CHECK(GetRect(&v, "#fx", &r) && r.x == 770 && r.y == 580, "position:fixed right/bottom pins to the viewport");
  CHECK(GetRect(&v, ".fl", &r) && r.x == 0 && r.y == 80, "first float at the left edge, after the relative box's layout position");
  {
    const std::string both = Js(&v, "(function(){var f=document.querySelectorAll('.fl');var o=[];"
                                    "for(var i=0;i<f.length;i++){var b=f[i].getBoundingClientRect();"
                                    "o.push(b.left+','+b.top);}return o.join(';');})()");
    CHECK_EQ(both, "0,80;50,80");
  }
  CHECK(GetRect(&v, "#flex", &r) && r.w == 300 && r.h == 40, "flex container size");
  CHECK_EQ(Js(&v, "(function(){var f=document.querySelectorAll('#flex>div');var o=[];"
                  "for(var i=0;i<f.length;i++){var b=f[i].getBoundingClientRect();"
                  "o.push(b.left+','+b.width+','+b.height);}return o.join(';');})()"),
           "0,100,40;100,100,40;200,100,40");
  CHECK_EQ(Js(&v, "(function(){var f=document.querySelectorAll('#tbl>div');var o=[];"
                  "for(var i=0;i<f.length;i++){var b=f[i].getBoundingClientRect();"
                  "o.push(b.left+','+b.width+','+b.height);}return o.join(';');})()"),
           "0,100,12;100,100,12");
  CHECK_EQ(Js(&v, "(function(){var f=document.querySelectorAll('.ib');var o=[];"
                  "for(var i=0;i<f.length;i++){var b=f[i].getBoundingClientRect();"
                  "o.push(b.left+','+b.top);}return o.join(';');})()"),
           "0,152;40,152");
  CHECK(GetRect(&v, "#grad", &r), "gradient element has a rect");
  Paint(&v);
  {
    const int gx = r.x, gy = r.y;
    const unsigned left = Pixel(&v, gx + 2, gy + 10), right = Pixel(&v, gx + 97, gy + 10),
                 mid = Pixel(&v, gx + 50, gy + 10);
    CHECK((left & 0xFFFFFF) < 0x0A0A0A, "linear-gradient starts black at the left");
    CHECK((right & 0xFFFFFF) > 0xF0F0F0, "linear-gradient ends white at the right");
    const int m = mid & 0xFF;
    CHECK(m > 105 && m < 150, "linear-gradient midpoint is mid grey");
  }
  CHECK(GetRect(&v, "#rad", &r), "rounded element has a rect");
  CHECK(Pixel(&v, r.x, r.y) == 0xFFFFFFFF, "border-radius:50% leaves the corner white");
  CHECK(Pixel(&v, r.x + 30, r.y + 30) == 0xFF00AA00, "border-radius:50% fills the centre green");
  CHECK(GetRect(&v, "#shadow", &r), "shadow element has a rect");
  CHECK(Pixel(&v, r.x + 20, r.y + r.h + 2) == 0xFFFF8800, "box-shadow spread paints outside the box");
  CHECK(Pixel(&v, r.x + 20, r.y + 20) == 0xFFFFFFFF, "box-shadow does not paint inside the box");
  CHECK(GetRect(&v, "#op", &r), "opacity element has a rect");
  {
    const int o = Pixel(&v, r.x + 10, r.y + 10) & 0xFF;
    CHECK(o > 120 && o < 134, "opacity:0.5 black over white is mid grey");
  }
  CHECK(GetRect(&v, "#tr", &r) && r.w == 20 && r.h == 40, "transform:rotate(90deg) swaps the bounding box");
  CHECK(GetRect(&v, "#ov", &r), "overflow element has a rect");
  CHECK(Pixel(&v, r.x + 10, r.y + 5) == 0xFF000000, "overflow:hidden shows the top of the child");
  CHECK(Pixel(&v, r.x + 10, r.y + 16) == 0xFFFFFFFF, "overflow:hidden clips the child below the box");
  CHECK(Pixel(&v, 605, 515) == 0xFFFF0000, "z-index 1 paints where it is alone");
  CHECK(Pixel(&v, 625, 515) == 0xFF0000FF, "higher z-index paints above");
  CHECK_EQ(Cs(&v, "#em", "fontSize"), "32px");
  CHECK_EQ(Cs(&v, "#rem", "fontSize"), "24px");
  CHECK(GetRect(&v, "#vw", &r) && r.w == 400, "vw unit = 1% of the viewport width");
  CHECK_EQ(Cs(&v, "#mq", "color"), "rgb(1, 2, 3)");
  CHECK(GetRect(&v, "#pad", &r), "padded element has a rect");
  CHECK_EQ(Cs(&v, "#pad", "paddingLeft"), "8px");
  CHECK_EQ(Cs(&v, "#pad", "paddingTop"), "4px");
  CHECK_EQ(Cs(&v, "#pad", "marginLeft"), "3px");
  CHECK_EQ(Cs(&v, "#pad", "borderLeftWidth"), "2px");
  CHECK_EQ(Cs(&v, "#pad", "boxSizing"), "content-box");
  CHECK(GetRect(&v, "#lh", &r) && r.h == 24, "line-height sets the line box height");
  /* :hover */
  CHECK(GetRect(&v, "#hover", &r), "hover element has a rect");
  Move(&v, r.x + 2, r.y + 2);
  CHECK_EQ(Cs(&v, "#hover", "color"), "rgb(9, 9, 9)");
}

E2E_TEST(css_animation_clock) {
  View v(400, 300, 1.0, nullptr);
  SetHtml(&v, "<div id=t></div><div id=a></div>",
          "#t{width:10px;height:10px;background:#000;transition:opacity 300ms linear}"
          "#a{position:absolute;left:0;top:50px;width:10px;height:10px;background:#000;"
          "animation:mv 1s linear forwards}@keyframes mv{from{left:0}to{left:100px}}");
  v.got_done = false;
  Pump(50);
  Js(&v, "window.__raf=0;(function f(){window.__raf++;requestAnimationFrame(f);})();"
         "document.getElementById('t').style.opacity='0';");
  Pump(140);
  const double mid = JsNum(&v, "parseFloat(getComputedStyle(document.getElementById('t')).opacity)");
  CHECK(mid > 0.0 && mid < 0.95, "CSS transition is under way after 140ms");
  const double x_mid = JsNum(&v, "document.getElementById('a').getBoundingClientRect().left");
  CHECK(x_mid < 100, "CSS animation is still under way after ~200ms");
  Pump(900);
  CHECK_NEAR(JsNum(&v, "parseFloat(getComputedStyle(document.getElementById('t')).opacity)"), 0.0, 0.001);
  CHECK_NEAR(JsNum(&v, "document.getElementById('a').getBoundingClientRect().left"), 100.0, 0.5);
  CHECK(JsNum(&v, "window.__raf") > 20, "requestAnimationFrame fires repeatedly");
  CHECK_EQ(Js(&v, "getComputedStyle(document.getElementById('a')).animationPlayState"), "running");
}

/* ------------------------------------------------------------------- fonts */

E2E_TEST(fonts) {
  View v(800, 600, 1.0, nullptr);
  SetHtml(&v,
      "<p id=p>text</p><h1 id=h1>H</h1><small id=sm>s</small>"
      "<span id=sans style='font-family:sans-serif'>A</span>"
      "<span id=serif style='font-family:serif'>A</span>"
      "<span id=mono style='font-family:monospace'>A</span>"
      "<div id=zh style='position:absolute;left:0;top:120px;font-family:\"Segoe UI\";"
      "font-size:48px;font-weight:700'>\xe4\xb8\xad\xe6\x96\x87\xe6\xb8\xb2\xe6\x9f\x93</div>"
      "<div id=normal style='position:absolute;left:0;top:220px;font-size:40px'>Handgloves 123</div>"
      "<div id=bold style='position:absolute;left:0;top:280px;font-size:40px;font-weight:bold'>Handgloves 123</div>"
      "<div id=ital style='position:absolute;left:0;top:340px;font-size:40px;font-style:italic'>Handgloves 123</div>"
      "<canvas id=c width=10 height=10></canvas>");
  CHECK_EQ(Cs(&v, "#p", "fontSize"), "16px");
  CHECK_EQ(Cs(&v, "#h1", "fontSize"), "32px");
  CHECK(Js(&v, "parseFloat(getComputedStyle(document.getElementById('sm')).fontSize)") == "13.3333" ||
            Cs(&v, "#sm", "fontSize") == "13px",
        "<small> is 0.83em of the default size");
  CHECK(JsBool(&v, "document.fonts.status==='loaded'"), "font loading settles");
  Paint(&v);
  R r;
  /* the generic families resolve to different faces: the same glyph line
   * must paint differently with sans-serif, serif and monospace */
  {
    R rs = {0, 0, 0, 0}, rr = {0, 0, 0, 0}, rm = {0, 0, 0, 0};
    const bool ok = GetRect(&v, "#sans", &rs) && GetRect(&v, "#serif", &rr) && GetRect(&v, "#mono", &rm);
    CHECK(ok, "generic family elements have rects");
    if (ok) {
      const int sans_w = rs.w, serif_w = rr.w, mono_w = rm.w;
      CHECK(sans_w != mono_w && serif_w != mono_w, "sans-serif / serif / monospace are different faces");
    }
  }
  CHECK(GetRect(&v, "#zh", &r) && r.w > 180, "CJK text advances by full em");
  CHECK(Dark(&v, r.x, r.y, r.w, r.h) > 1500, "CJK glyphs render (fallback to a CJK font)");
  CHECK(GetRect(&v, "#normal", &r), "normal text rect");
  const int normal_dark = Dark(&v, r.x, r.y, r.w, r.h);
  const int normal_w = r.w;
  R rb;
  CHECK(GetRect(&v, "#bold", &rb), "bold text rect");
  const int bold_dark = Dark(&v, rb.x, rb.y, rb.w, rb.h);
  CHECK(bold_dark > normal_dark * 110 / 100, "bold text paints more pixels than normal");
  CHECK(rb.w >= normal_w, "bold text is not narrower than normal");
  R ri;
  CHECK(GetRect(&v, "#ital", &ri), "italic text rect");
  CHECK(Dark(&v, ri.x, ri.y, ri.w, ri.h) > normal_dark / 2, "italic text renders");
  /* text metrics agree between layout and canvas 2D */
  CHECK_NEAR(JsNum(&v, "(function(){var s=document.getElementById('normal');"
                       "var c=document.getElementById('c').getContext('2d');"
                       "c.font=getComputedStyle(s).fontStyle+' '+getComputedStyle(s).fontWeight+' '"
                       "+getComputedStyle(s).fontSize+' '+getComputedStyle(s).fontFamily;"
                       "return c.measureText('Handgloves 123').width/s.getBoundingClientRect().width;})()"),
             1.0, 0.02);
  /* every glyph has ink: a line of ASCII text leaves no blank boxes */
  CHECK(JsBool(&v, "(function(){var c=document.getElementById('c');c.width=300;c.height=60;"
                   "var g=c.getContext('2d');g.fillStyle='#000';g.font='20px sans-serif';"
                   "g.fillText('The quick brown fox',2,30);var d=g.getImageData(0,0,300,60).data,n=0;"
                   "for(var i=0;i<d.length;i+=4)if(d[i]<128)n++;return n>800;})()"),
        "canvas 2D text renders glyphs");
}

/* ---------------------------------------------------------- native controls */

E2E_TEST(controls) {
  View v(800, 600, 1.0, nullptr);
  SetHtml(&v,
      "<input id=t value='ab'><input id=pw type=password value='secret'>"
      "<button id=b onclick='window.__btn=(window.__btn||0)+1'>Go</button>"
      "<select id=s><option value=1>One</option><option value=2>Two</option></select>"
      "<input id=c type=checkbox><input id=c2 type=checkbox checked>"
      "<input id=r1 type=radio name=g><input id=r2 type=radio name=g checked>"
      "<textarea id=ta style='width:120px;height:40px'>line1<br>line2<br>line3</textarea>"
      "<progress id=pg value=40 max=100></progress><input id=rg type=range min=0 max=100 value=60>"
      "<input id=num type=number value=5><br><input id=dis disabled><button id=db disabled>D</button>"
      "<div style='width:30px;height:30px;background:#000' onclick='this.style.background=\"#0f0\"' id=box></div>");
  Paint(&v);
  R r;
  CHECK(GetRect(&v, "#t", &r) && NonWhite(&v, r.x, r.y, r.w, r.h) > r.w, "text input is painted (border + text)");
  CHECK(GetRect(&v, "#pw", &r) && NonWhite(&v, r.x, r.y, r.w, r.h) > r.w, "password input is painted");
  CHECK(GetRect(&v, "#b", &r) && NonWhite(&v, r.x, r.y, r.w, r.h) > r.w * r.h / 2, "button has a filled face");
  CHECK(GetRect(&v, "#s", &r) && NonWhite(&v, r.x, r.y, r.w, r.h) > r.w * 3, "select is painted with its arrow");
  CHECK(GetRect(&v, "#c", &r), "checkbox rect");
  const int unchecked = NonWhite(&v, r.x, r.y, r.w, r.h);
  CHECK(unchecked > 30, "unchecked checkbox has a visible border");
  R r2;
  CHECK(GetRect(&v, "#c2", &r2), "checked checkbox rect");
  CHECK(Dark(&v, r2.x, r2.y, r2.w, r2.h) >= 8, "checked checkbox shows its mark");
  CHECK(GetRect(&v, "#r1", &r), "radio rect");
  const int radio_off = NonWhite(&v, r.x, r.y, r.w, r.h);
  CHECK(radio_off > 30, "radio button has a visible ring");
  CHECK(GetRect(&v, "#r2", &r2), "checked radio rect");
  CHECK(Dark(&v, r2.x, r2.y, r2.w, r2.h) >= 8, "checked radio shows its dot");
  CHECK(GetRect(&v, "#ta", &r) && NonWhite(&v, r.x, r.y, r.w, r.h) > r.w * 2, "textarea is painted");
  CHECK(GetRect(&v, "#pg", &r) && NonWhite(&v, r.x, r.y, r.w, r.h) > r.w * 2, "progress bar is painted");
  CHECK(GetRect(&v, "#rg", &r) && NonWhite(&v, r.x, r.y, r.w, r.h) > r.w, "range slider is painted");
  CHECK(GetRect(&v, "#num", &r), "number input rect");
  CHECK(GetRect(&v, "#dis", &r) && NonWhite(&v, r.x, r.y, r.w, r.h) > r.w, "disabled input is painted");
  /* interaction through real mouse events */
  CHECK(GetRect(&v, "#b", &r), "button rect");
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  CHECK_EQ(Js(&v, "window.__btn||0"), "1");
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  CHECK_EQ(Js(&v, "window.__btn||0"), "2");
  CHECK(GetRect(&v, "#c", &r), "checkbox rect");
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  CHECK_EQ(Js(&v, "document.getElementById('c').checked"), "true");
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  CHECK_EQ(Js(&v, "document.getElementById('c').checked"), "false");
  CHECK(GetRect(&v, "#r1", &r), "radio rect");
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  CHECK_EQ(Js(&v, "document.getElementById('r1').checked+'|'+document.getElementById('r2').checked"),
           "true|false");
  CHECK(GetRect(&v, "#box", &r), "box rect");
  Click(&v, r.x + 5, r.y + 5);
  CHECK_EQ(Cs(&v, "#box", "backgroundColor"), "rgb(0, 255, 0)");
  /* disabled controls ignore clicks */
  CHECK(GetRect(&v, "#db", &r), "disabled button rect");
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  CHECK_EQ(Js(&v, "document.activeElement===document.body"), "true");
  /* form state */
  CHECK_EQ(Js(&v, "document.getElementById('s').value"), "1");
  CHECK_EQ(Js(&v, "document.getElementById('rg').value"), "60");
  CHECK_EQ(Js(&v, "document.getElementById('pg').value"), "40");
}

E2E_TEST(select_popup) {
  View v(400, 300, 1.0, nullptr);
  SetHtml(&v, "<select id=s style='margin:20px'><option value=a>Alpha</option>"
              "<option value=b>Beta</option><option value=c>Gamma</option></select>");
  R r;
  CHECK(GetRect(&v, "#s", &r), "select rect");
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  /* the popup is a page popup: it must be open now and painted over the page */
  Paint(&v);
  CHECK(NonWhite(&v, r.x, r.y + r.h + 2, r.w, 40) > 40, "select popup list is painted below the select");
  /* keyboard inside the popup: down moves the highlight, enter commits */
  Press(&v, 0x28);  /* VK_DOWN */
  Press(&v, 0x0D);  /* VK_RETURN */
  Pump(100);
  CHECK_EQ(Js(&v, "document.getElementById('s').value"), "b");
  Paint(&v);
  CHECK(NonWhite(&v, r.x, r.y + r.h + 2, r.w, 40) == 0, "select popup closed after choosing");
  /* click outside dismisses */
  Click(&v, r.x + r.w / 2, r.y + r.h / 2);
  Paint(&v);
  CHECK(NonWhite(&v, r.x, r.y + r.h + 2, r.w, 40) > 40, "select popup reopens");
  Click(&v, 380, 280);
  Paint(&v);
  CHECK(NonWhite(&v, r.x, r.y + r.h + 2, r.w, 40) == 0, "clicking outside dismisses the popup");
  CHECK_EQ(Js(&v, "document.getElementById('s').value"), "b");
}

/* -------------------------------------------------------------- scrolling */

/* the Aura thumb is #C1C1C1 on the #F1F1F1 track: detect it by its own
 * gray (Dark() < 96 never matches the thumb - it only matched the stale
 * buffer pixels of the arrow buttons, see the tiny_theme arrow fix) */
static int Thumb(View* v, int x, int y, int w, int h) {
  int n = 0;
  for (int yy = y; yy < y + h; ++yy)
    for (int xx = x; xx < x + w; ++xx) {
      const unsigned c = Pixel(v, xx, yy);
      const unsigned r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
      if (r >= 0xB6 && r <= 0xCC && g >= 0xB6 && g <= 0xCC && b >= 0xB6 && b <= 0xCC) ++n;
    }
  return n;
}

E2E_TEST(scrolling) {
  View v(300, 200, 1.0, nullptr);
  SetHtml(&v, "<div style='height:3000px;background:linear-gradient(#fff,#000)'></div>"
              "<div style='width:2000px;height:10px'></div>");
  Paint(&v);
  /* the engine asks GetSystemMetrics(SM_CXVSCROLL) too (tiny_theme
   * ScrollBarWidth): 17 at 96dpi, 26 at 144dpi - a hard-coded 17 misses the
   * whole scrollbar on scaled displays */
  const int sb = GetSystemMetrics(SM_CXVSCROLL);
  CHECK(NonWhite(&v, 300 - sb, 0, sb, 200) > sb * 180, "vertical scrollbar track is painted");
  CHECK(NonWhite(&v, 0, 200 - sb, 300, sb) > 180 * sb, "horizontal scrollbar track is painted");
  /* the top button is sb tall and the thumb starts right below it */
  CHECK(Thumb(&v, 300 - sb + 3, sb + 3, sb - 6, 8) > 4, "scrollbar thumb is painted at the top");
  CHECK(Thumb(&v, 300 - sb + 3, 100, sb - 6, 8) == 0, "no thumb in the middle of the track");
  Wheel(&v, 0, -1, 150, 100);  /* negative = wheel towards the user = scroll down */
  CHECK_NEAR(JsNum(&v, "scrollY"), 100.0, 0.6);
  Wheel(&v, 0, -14, 150, 100);
  CHECK_NEAR(JsNum(&v, "scrollY"), 1500.0, 2.0);
  Paint(&v);
  /* diagnostics on failure: a per-row profile of the scrollbar column */
  if (Thumb(&v, 300 - sb + 3, sb + 3, sb - 6, 8) != 0 ||
      Thumb(&v, 300 - sb + 3, 84, sb - 6, 8) <= 4) {
    for (int y = 0; y < 200 - sb; y += 2) {
      fprintf(stderr, "[scrolling] y=%-3d dark=%-4d thumb=%-4d nonwhite=%-4d\n", y,
              Dark(&v, 300 - sb + 3, y, sb - 6, 2), Thumb(&v, 300 - sb + 3, y, sb - 6, 2),
              NonWhite(&v, 300 - sb + 3, y, sb - 6, 2));
    }
  }
  CHECK(Thumb(&v, 300 - sb + 3, sb + 3, sb - 6, 8) == 0, "thumb left the top after scrolling");
  CHECK(Thumb(&v, 300 - sb + 3, 84, sb - 6, 8) > 4, "thumb is around the middle at scrollY 1500 of 3000");
  for (int i = 0; i < 16; ++i) Wheel(&v, 0, 1, 150, 100);  /* back to the top */
  CHECK_NEAR(JsNum(&v, "scrollY"), 0.0, 0.6);
  /* shift+wheel and horizontal wheel: negative ticks scroll right */
  Wheel(&v, -1, 0, 150, 100);
  CHECK(JsNum(&v, "scrollX") > 20 && JsNum(&v, "scrollX") < 130, "shift+wheel scrolls sideways");
  /* wheel event is dispatched to the page first */
  Js(&v, "window.__w=[];addEventListener('wheel',function(e){window.__w.push([e.deltaX,e.deltaY,e.deltaMode]);e.preventDefault();},{passive:false});");
  Wheel(&v, 0, -2, 150, 100);
  CHECK_EQ(Js(&v, "window.__w.length+'|'+window.__w[0][1]+'|'+window.__w[0][2]"), "1|200|0");
  /* keyboard scrolling: page down / arrows / space */
  /* (the wheel listener above now swallows wheel scrolling; scroll by script) */
  Js(&v, "scrollTo(0,0);");
  Press(&v, 0x22);  /* VK_NEXT */
  CHECK(JsNum(&v, "scrollY") > 100, "PageDown scrolls the page");
  Press(&v, 0x26);  /* VK_UP */
  Press(&v, 0x28);  /* VK_DOWN */
  Press(&v, 0x24);  /* VK_HOME */
  CHECK_NEAR(JsNum(&v, "scrollY"), 0.0, 0.6);
  /* programmatic scroll + scroll event */
  Js(&v, "window.__se=0;addEventListener('scroll',function(){window.__se++;});");
  Js(&v, "scrollTo(0,500);");
  Pump(60);
  CHECK(JsNum(&v, "window.__se") >= 1, "scroll event fires for programmatic scrolls");
  CHECK_NEAR(JsNum(&v, "scrollY"), 500.0, 0.6);
}

/* ---------------------------------------------------------------- keyboard */

E2E_TEST(keyboard_input) {
  View v(400, 300, 1.0, nullptr);
  SetHtml(&v, "<input id=a><input id=b><div id=log></div>"
              "<script>window.__k=[];document.addEventListener('keydown',function(e){"
              "window.__k.push([e.type,e.key,e.keyCode,e.charCode,e.shiftKey,e.ctrlKey,e.altKey,e.target.id]);},true);"
              "document.addEventListener('keypress',function(e){window.__k.push(['press',e.key,e.charCode]);},true);"
              "document.addEventListener('keyup',function(e){window.__k.push(['up',e.key]);},true);</script>");
  R r;
  GetRect(&v, "#a", &r);
  Click(&v, r.x + 10, r.y + r.h / 2);
  CHECK_EQ(Js(&v, "document.activeElement.id"), "a");
  TypeText(&v, "hello");
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "hello");
  TypeText(&v, " H");
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "hello H");
  TypeChar(&v, "3", TINY_MOD_SHIFT);
  CHECK_EQ(Js(&v, "document.getElementById('a').value.substr(-1)"), "#");
  Press(&v, 0x08);  /* backspace */
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "hello H");
  /* caret navigation + overwrite */
  Press(&v, 0x23);  /* VK_END */
  Press(&v, 0x25);  /* left */
  TypeChar(&v, "J");
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "hello JH");
  /* selection + delete */
  Press(&v, 0x25, TINY_MOD_SHIFT);
  Press(&v, 0x25, TINY_MOD_SHIFT);
  Press(&v, 0x2E);  /* delete */
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "helloH");  /* selection was " J" */
  /* deleting a selection parks the caret at the range start (before the
   * H); move to the end so the typing below appends */
  Press(&v, 0x23);  /* VK_END */
  TypeChar(&v, "\xe4\xbd\xa0");            /* U+4F60 */
  TypeChar(&v, "\xf0\x90\x80\x80");        /* U+10000 (surrogate pair) */
  CHECK_EQ(Js(&v, "document.getElementById('a').value.length+'|'+document.getElementById('a').value.charCodeAt(6).toString(16)"),
           "9|4f60");
  CHECK_EQ(Js(&v, "document.getElementById('a').value.charCodeAt(7).toString(16)+'|'+document.getElementById('a').value.charCodeAt(8).toString(16)"),
           "d800|dc00");
  /* event object fields as the DOM spec defines them */
  Js(&v, "window.__k=[];");
  Press(&v, 0x41, TINY_MOD_SHIFT);  /* Shift+A without a char: keydown+keyup */
  TypeChar(&v, "a");
  Press(&v, 0x0D);                 /* Enter */
  CHECK_EQ(Js(&v, "window.__k.map(function(k){return k.join('/')}).join(';')"),
           "keydown/A/65/0/true/false/false/a;up/A;keydown/a/65/0/false/false/false/a;"
           "press/a/97;up/a;keydown/Enter/13/0/false/false/false/a;up/Enter");
  /* Tab moves the focus forward, Shift+Tab back */
  Press(&v, 0x09);
  CHECK_EQ(Js(&v, "document.activeElement.id"), "b");
  Press(&v, 0x09, TINY_MOD_SHIFT);
  CHECK_EQ(Js(&v, "document.activeElement.id"), "a");
  /* Ctrl+A selects everything, typing replaces it */
  Press(&v, 0x41, TINY_MOD_CTRL);
  TypeChar(&v, "x");
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "x");
  /* Enter in a text input fires keydown/keypress but inserts nothing */
  Press(&v, 0x0D);
  TypeChar(&v, "\r");
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "x");
  /* e.code names the physical key regardless of layout / modifiers */
  CHECK_EQ(Js(&v, "window.__codes=[];window.__h=function(e){window.__codes.push(e.code);};"
                  "document.addEventListener('keydown',window.__h);'armed'"),
           "armed");
  Press(&v, 0x28);
  CHECK_EQ(Js(&v, "window.__codes.join()"), "ArrowDown");
  CHECK_EQ(Js(&v, "window.__codes=[];'armed'"), "armed");
  Press(&v, 0x41, TINY_MOD_CTRL);
  CHECK_EQ(Js(&v, "window.__codes.join()"), "KeyA");
  Js(&v, "document.removeEventListener('keydown',window.__h);'ok'");
  /* a textarea takes newlines */
  SetHtml(&v, "<textarea id=ta></textarea><div tabindex=0 id=d></div>");
  R t;
  GetRect(&v, "#ta", &t);
  Click(&v, t.x + 5, t.y + 5);
  TypeText(&v, "ab");
  TypeChar(&v, "\r");  /* Enter: keydown + the '\r' character, as Windows delivers it */
  TypeText(&v, "cd");
  CHECK_EQ(Js(&v, "document.getElementById('ta').value"), "ab\ncd");
  /* typing outside an editable: keys still reach the document */
  R d;
  GetRect(&v, "#d", &d);
  Click(&v, d.x + 2, d.y + 2);
  Js(&v, "window.__esc=0;document.addEventListener('keydown',function(e){if(e.key==='Escape')window.__esc++;});");
  Press(&v, 0x1B);
  CHECK_EQ(Js(&v, "window.__esc"), "1");
}

E2E_TEST(clipboard_editing) {
  View v(400, 300, 1.0, nullptr);
  SetHtml(&v, "<input id=a value=''><input id=b value=''><div id=c contenteditable></div>");
  R r;
  const std::string saved = ClipGet();
  GetRect(&v, "#a", &r);
  Click(&v, r.x + 5, r.y + r.h / 2);
  TypeText(&v, "clip me");
  Press(&v, 0x41, TINY_MOD_CTRL);
  Press(&v, 0x43, TINY_MOD_CTRL);  /* copy */
  Pump(50);
  CHECK_EQ(ClipGet(), "clip me");
  R rb;
  GetRect(&v, "#b", &rb);
  Click(&v, rb.x + 5, rb.y + rb.h / 2);
  Press(&v, 0x56, TINY_MOD_CTRL);  /* paste */
  Pump(50);
  CHECK_EQ(Js(&v, "document.getElementById('b').value"), "clip me");
  Press(&v, 0x5A, TINY_MOD_CTRL);  /* undo */
  Pump(50);
  CHECK_EQ(Js(&v, "document.getElementById('b').value"), "");
  Press(&v, 0x59, TINY_MOD_CTRL);  /* redo */
  Pump(50);
  CHECK_EQ(Js(&v, "document.getElementById('b').value"), "clip me");
  /* cut */
  Press(&v, 0x41, TINY_MOD_CTRL);
  Press(&v, 0x58, TINY_MOD_CTRL);
  Pump(50);
  CHECK_EQ(Js(&v, "document.getElementById('b').value"), "");
  /* contenteditable paste */
  R rc;
  GetRect(&v, "#c", &rc);
  Click(&v, rc.x + 2, rc.y + 2);
  Press(&v, 0x56, TINY_MOD_CTRL);
  Pump(50);
  CHECK_EQ(Js(&v, "document.getElementById('c').textContent"), "clip me");
  /* execCommand path from script */
  ClipSet("from script");
  Pump(20);
  CHECK(JsBool(&v, "(function(){document.getElementById('a').focus();"
                   "document.getElementById('a').select();"
                   "var ok=document.execCommand('insertText',false,'typed');return ok;})()"),
        "document.execCommand('insertText') works");
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "typed");
  ClipSet(saved);
}

/* ------------------------------------------------------------------- mouse */

E2E_TEST(mouse_events) {
  View v(400, 300, 1.0, nullptr);
  SetHtml(&v,
      "<a id=l href='#x' title='the tip' style='display:block;width:100px;height:20px'>link</a>"
      "<input id=i style='margin-top:20px'><div id=d style='width:60px;height:40px;background:#eee'></div>"
      "<script>window.__ev=[];['mousedown','mouseup','click','dblclick','mousemove','contextmenu',"
      "'mouseover','mouseout','mouseenter','mouseleave'].forEach(function(t){"
      "document.addEventListener(t,function(e){window.__ev.push(t+':'+e.clientX+','+e.clientY+':'+e.button+':'+e.detail+':'+(e.target.id||e.target.tagName));},true);});"
      "document.getElementById('d').addEventListener('contextmenu',function(e){e.preventDefault();});</script>");
  R r;
  GetRect(&v, "#d", &r);
  Move(&v, r.x + 5, r.y + 6);
  Click(&v, r.x + 10, r.y + 20);
  const std::string ev = Js(&v, "window.__ev.join('|')");
  {
    const std::string at = ":" + ToStr(r.x + 10) + "," + ToStr(r.y + 20) + ":0:1:d";
    CHECK(ev.find("mousedown" + at) != std::string::npos, "mousedown has css coordinates, button and target");
    CHECK(ev.find("mouseup" + at) != std::string::npos, "mouseup is dispatched");
    CHECK(ev.find("click" + at) != std::string::npos, "click is dispatched");
  }
  CHECK(ev.find("mouseenter") != std::string::npos && ev.find("mouseover") != std::string::npos,
        "mouseenter/mouseover fire when the pointer arrives");
  Js(&v, "window.__ev=[];");
  Click(&v, r.x + 11, r.y + 21);
  Click(&v, r.x + 11, r.y + 21);
  CHECK(JsBool(&v, "window.__ev.some(function(e){return e.indexOf('click:')===0&&e.split(':')[3]==='2'})"),
        "second click within the double-click time has detail 2");
  CHECK(JsBool(&v, "window.__ev.some(function(e){return e.indexOf('dblclick')===0})"), "dblclick fires");
  Js(&v, "window.__ev=[];");
  RightClick(&v, r.x + 12, r.y + 22);
  /* #d preventDefaults its own contextmenu event, so Blink suppresses the
   * default menu and never asks the host; the page still sees the event */
  CHECK(v.menu_calls == 0, "a page-handled contextmenu keeps the host menu away");
  CHECK(JsBool(&v, "window.__ev.some(function(e){return e.indexOf('contextmenu:')===0})"),
        "right click dispatches the contextmenu event");
  CHECK(v.menu_link.empty(), "no link under the pointer");
  CHECK(JsBool(&v, "window.__ev.some(function(e){return e.indexOf('mousedown:')===0&&e.split(':')[2]==='2'})"),
        "right button reports button 2");
  /* context menu on a link: the host gets the link URL and edit commands */
  GetRect(&v, "#l", &r);
  v.menu_calls = 0;
  v.menu_items.clear();
  RightClick(&v, r.x + 5, r.y + 5);
  CHECK(v.menu_calls == 1, "menu requested over the link");
  CHECK(v.menu_items.size() >= 3, "the menu carries items");
  CHECK_EQ(v.menu_link, "http://e2e.local/page.html#x");
  {
    bool has_copy_link = false, has_inspect = false, has_separator = false;
    for (size_t i = 0; i < v.menu_items.size(); ++i) {
      if (v.menu_items[i].action == TINY_ACTION_COPY_LINK) has_copy_link = true;
      if (v.menu_items[i].action == TINY_ACTION_INSPECT) has_inspect = true;
      if (v.menu_items[i].type == TINY_MENU_SEPARATOR) has_separator = true;
    }
    CHECK(has_copy_link, "link menu offers 'copy link address'");
    CHECK(has_inspect, "menu offers 'Inspect'");
    CHECK(has_separator, "menu has separators");
  }
  /* mouse leave */
  Js(&v, "window.__ev=[];");
  Move(&v, 390, 290);
  tinyWebViewMouseLeave(v.view);
  Pump(20);
  CHECK(JsBool(&v, "window.__ev.some(function(e){return e.indexOf('mouseleave')===0})"), "mouseleave reaches the page");
  /* cursors */
  v.cursors.clear();
  Move(&v, r.x + 5, r.y + 5);
  CHECK(std::find(v.cursors.begin(), v.cursors.end(), 2) != v.cursors.end(), "pointer becomes a hand over a link");
  v.cursors.clear();
  GetRect(&v, "#i", &r);
  Move(&v, r.x + 10, r.y + r.h / 2);
  CHECK(std::find(v.cursors.begin(), v.cursors.end(), 3) != v.cursors.end(), "pointer becomes an I-beam over an input");
  v.cursors.clear();
  Move(&v, 390, 290);
  CHECK(std::find(v.cursors.begin(), v.cursors.end(), 0) != v.cursors.end(), "pointer is an arrow elsewhere");
  /* tooltips */
  GetRect(&v, "#l", &r);
  v.tooltip.clear();
  Move(&v, r.x + 6, r.y + 6);
  Pump(1500);
  CHECK_EQ(v.tooltip, "the tip");
  Move(&v, 390, 290);
  Pump(100);
  CHECK(v.tooltip.empty(), "tooltip clears when the pointer leaves");
}

/* --------------------------------------------------------------------- IME */

E2E_TEST(ime_composition) {
  View v(400, 300, 1.0, nullptr);
  SetHtml(&v, "<input id=a><script>window.__c=[];['compositionstart','compositionupdate','compositionend',"
              "'input'].forEach(function(t){document.getElementById('a').addEventListener(t,function(e){"
              "window.__c.push(t+':'+(e.data||''));});});</script>");
  R r;
  GetRect(&v, "#a", &r);
  Click(&v, r.x + 10, r.y + r.h / 2);
  CHECK_EQ(tinyWebViewImeSetComposition(v.view, "ni", 2), TINY_OK);
  Pump(30);
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "ni");
  CHECK_EQ(tinyWebViewImeIsComposing(v.view), 1);
  CHECK_EQ(tinyWebViewImeSetComposition(v.view, "ni hao", 6), TINY_OK);
  Pump(30);
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "ni hao");
  CHECK_EQ(tinyWebViewImeCommit(v.view, "\xe4\xbd\xa0\xe5\xa5\xbd"), TINY_OK);  /* ni hao */
  Pump(30);
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "\xe4\xbd\xa0\xe5\xa5\xbd");
  CHECK_EQ(tinyWebViewImeIsComposing(v.view), 0);
  /* M49 fires `input` as a plain bubble Event with no `data` (that arrived
   * with InputEvent in a later Chrome); composition events do carry data. */
  CHECK_EQ(Js(&v, "window.__c.join('|')"),
           "compositionstart:|compositionupdate:ni|input:|compositionupdate:ni hao|input:|"
           "compositionend:\xe4\xbd\xa0\xe5\xa5\xbd|input:");
  /* cancelling drops the preedit */
  CHECK_EQ(tinyWebViewImeSetComposition(v.view, "x", 1), TINY_OK);
  CHECK_EQ(tinyWebViewImeCancel(v.view), TINY_OK);
  Pump(30);
  CHECK_EQ(Js(&v, "document.getElementById('a').value"), "\xe4\xbd\xa0\xe5\xa5\xbd");
  CHECK(tinyWebViewGetTextInputType(v.view) == 1 /* WebTextInputTypeText */, "focused input reports its text input type");
  /* with no editable focused there is no composition target */
  SetHtml(&v, "<div>text</div>");
  CHECK(tinyWebViewGetTextInputType(v.view) == 0 /* None */, "no editable focused -> input type none");
}

/* ----------------------------------------------------------------- dialogs */

E2E_TEST(dialogs) {
  View v(400, 300, 1.0, nullptr);
  SetHtml(&v, "<script>window.__r=null;</script>");
  CHECK_EQ(Js(&v, "(function(){alert('watch out');return 'ok';})()"), "ok");
  CHECK_EQ(v.alert_msg, "watch out");
  v.confirm_answer = 1;
  CHECK_EQ(Js(&v, "confirm('proceed?')"), "true");
  CHECK_EQ(v.confirm_msg, "proceed?");
  v.confirm_answer = 0;
  CHECK_EQ(Js(&v, "confirm('sure?')"), "false");
  v.prompt_value = "answer";
  v.prompt_answer = 1;
  CHECK_EQ(Js(&v, "prompt('name?','default')"), "answer");
  CHECK_EQ(v.prompt_msg, "name?");
  v.prompt_answer = 0;
  CHECK_EQ(Js(&v, "prompt('name?','d')"), "null");
  /* navigation away from a dirty form honours beforeunload */
  CHECK(Load(&v, "<form><input id=i></form>"), "page with a form loads");
  Click(&v, 5, 5);
  TypeText(&v, "dirty");
  v.confirm_answer = 1;  /* user confirms leaving */
  CHECK(LoadURL(&v, "about:blank"), "navigation with a dirty form completes");
  CHECK_EQ(Js(&v, "location.href"), "about:blank");
}

/* ------------------------------------------------------------------ console */

E2E_TEST(console_callback) {
  View v(400, 300, 1.0, nullptr);
  Load(&v, "<!DOCTYPE html><html><head><script>\n"
           "console.log('plain', 42);\n"
           "console.warn('careful');\n"
           "console.error('broken');\n"
           "console.info('fyi');\n"
           "console.debug('dbg');\n"
           "setTimeout(function(){ throw new Error('boom'); }, 0);\n"
           "</script></head><body></body></html>",
        "http://e2e.local/console.html");
  Pump(200);
  const std::string text = [&]() {
    std::string all;
    for (size_t i = 0; i < v.console.size(); ++i) all += ToStr(v.console[i].level) + ":" + v.console[i].msg + "|" + v.console[i].source + ":" + ToStr(v.console[i].line) + "\n";
    return all;
  }();
  CHECK(v.console.size() >= 6, "every console call reaches the host");
  /* patches 0006-0008: every argument is joined into the text (Blink alone
   * reports only the first one through didAddMessageToConsole) */
  CHECK(text.find("1:plain 42|http://e2e.local/console.html:2\n") != std::string::npos, "console.log has level, every argument, source url and line");
  CHECK(text.find("2:careful") != std::string::npos, "console.warn is level 2");
  CHECK(text.find("3:broken") != std::string::npos, "console.error is level 3");
  CHECK(text.find("5:fyi") != std::string::npos, "console.info is level 5");
  CHECK(text.find("4:dbg") != std::string::npos, "console.debug is level 4");
  CHECK(text.find("Uncaught Error: boom") != std::string::npos, "uncaught exceptions reach the host console");
  /* console.trace / table / group do not crash; objects are formatted */
  CHECK_EQ(Js(&v, "console.trace();console.table([{a:1}]);console.group('g');console.groupEnd();'done'"), "done");
}

/* antialiased rounded corners at several canvas positions (an Skia raster
 * clip regression would show as a square or shifted corner) */

/* failure diagnostics: 5x5 pixel dump (0xAARRGGBB) around a probe point */
static void Dump5x5(View* v, int cx, int cy) {
  fprintf(stderr, "    pixels around (%d,%d):\n", cx, cy);
  for (int y = cy - 2; y <= cy + 2; ++y) {
    fprintf(stderr, "      y=%3d:", y);
    for (int x = cx - 2; x <= cx + 2; ++x) fprintf(stderr, " %08X", Pixel(v, x, y));
    fputc('\n', stderr);
  }
  fflush(stderr);
}

E2E_TEST(rounded_corners) {
  View v(800, 600, 1.0, nullptr);
  SetHtml(&v,
      "<div id=a></div><div id=b></div><div id=c></div><div id=d></div>"
      "<div id=e style='position:absolute;left:300px;top:0;width:100px;height:20px;"
      "background:#000;border-radius:10px'></div>",
      "#a,#b,#c,#d{position:absolute;top:0;width:60px;height:60px;border-radius:50%;background:#0a0}"
      "#a{left:0}#b{left:10px}#d{left:200px}"
      "#c{left:10px;top:80px;border-radius:10px}");
  Paint(&v);
  const char* ids[] = {"#a", "#b", "#c", "#d"};
  /* The old probes (local +13,+5 and +13,+1) sit OUTSIDE a 60x60 50%-circle
   * (distance 30.2 and 33.6 from the centre vs r=30): #a/#d fail on white
   * background, #b passes only because #a paints green underneath, #c (r=10
   * corner arcs) genuinely contains both points. Probe instead along each
   * element's free diagonal (the corner #a and #b share has the neighbour's
   * green underneath, so #a scans its bottom-left and #b its top-right
   * anti-diagonal; #c and #d face plain background). The 50% boundary
   * crosses the diagonal at local ~8.8 (arc centre 30,30); #c's r=10 arc at
   * ~2.9. A green(0,170,0)/white blend keeps R==B with G>R, so requiring a
   * blend pixel in the run pins the antialiased edge. */
  const int kScanFrom[] = {48, 6, 6, 6};
  const int kScanTo[] = {52, 12, 9, 12};
  const bool kAntiDiagonal[] = {true, true, false, false};
  for (int i = 0; i < 4; ++i) {
    R r = {0, 0, 0, 0};
    CHECK(GetRect(&v, ids[i], &r) && r.w == 60 && r.h == 60, ids[i]);
    if (r.w != 60) continue;
    CHECK(Pixel(&v, r.x, r.y) == 0xFFFFFFFF, "the corner pixel is background");
    CHECK(Pixel(&v, r.x + 30, r.y + 30) == 0xFF00AA00, "the centre is painted");
    /* 5px inside the top edge: fully covered for the circles (distance 25
     * from the centre) and past #c's r=10 corner arcs */
    const unsigned covered = Pixel(&v, r.x + 30, r.y + 5);
    if (covered != 0xFF00AA00) Dump5x5(&v, r.x + 30, r.y + 5);
    CHECK(covered == 0xFF00AA00, "fully covered pixels are painted");
    bool blended = false;
    int px = r.x + 30, py = r.y + 30;
    for (int k = kScanFrom[i]; k <= kScanTo[i]; ++k) {
      if (i == 2) {  /* #c: the r=10 corner's AA runs along the top edge */
        px = r.x + k;
        py = r.y;
      } else {
        px = r.x + (kAntiDiagonal[i] ? 60 - k : k);
        py = r.y + k;
      }
      const unsigned c = Pixel(&v, px, py);
      const unsigned red = (c >> 16) & 0xFF, grn = (c >> 8) & 0xFF, blue = c & 0xFF;
      if (red == blue && red > 0 && red < 250 && grn > red) { blended = true; break; }
    }
    if (!blended) Dump5x5(&v, px, py);
    CHECK(blended, "the diagonal edge is antialiased");
  }
  R e = {0, 0, 0, 0};
  CHECK(GetRect(&v, "#e", &e) && e.w == 100 && e.h == 20, "pill element rect");
  if (e.w == 100) {
    CHECK(Pixel(&v, e.x, e.y) == 0xFFFFFFFF, "pill corner is background");
    CHECK(Pixel(&v, e.x + 50, e.y + 10) == 0xFF000000, "pill centre is painted");
    CHECK(Pixel(&v, e.x + 2, e.y + 10) == 0xFF000000, "pill left-middle is painted");
    CHECK(Pixel(&v, e.x + 97, e.y + 10) == 0xFF000000, "pill right-middle is painted");
  }
}

/* A CSS filter on a stacked element. Blink's FilterPainter asks the platform
 * for compositorSupport()->createFilterOperations() before it records the
 * filter; tiny has no compositor, so until patches/0044 the first painted
 * filter was a null dereference. The DevTools front-end's tooltips carry a
 * drop-shadow, so hovering a tab of the built-in DevTools window took the
 * whole process down. */
E2E_TEST(css_filter) {
  View v(260, 120, 1.0, nullptr);
  SetHtml(&v,
      "<div style='position:absolute;left:20px;top:20px;width:60px;height:40px;background:#000;"
      "-webkit-filter:drop-shadow(0 1px 2px rgba(0,0,0,0.6))'></div>"
      "<div style='position:absolute;left:140px;top:20px;width:60px;height:60px;background:#f00;"
      "-webkit-filter:blur(4px)'></div>");
  Paint(&v);  /* the access violation was here */
  CHECK(Pixel(&v, 50, 40) == 0xFF000000, "the drop-shadowed box is painted");
  const unsigned below = Pixel(&v, 50, 61), away = Pixel(&v, 50, 75);
  const unsigned r = (below >> 16) & 0xFF, g = (below >> 8) & 0xFF, b = below & 0xFF;
  if (!(r == g && g == b && r < 0xE0)) Dump5x5(&v, 50, 61);
  CHECK(r == g && g == b && r < 0xE0, "its drop shadow is painted on the row under the box");
  CHECK(away == 0xFFFFFFFF, "and fades out further down");
  const unsigned edge = Pixel(&v, 140, 50);
  const unsigned er = (edge >> 16) & 0xFF, eg = (edge >> 8) & 0xFF, eb = edge & 0xFF;
  CHECK(er > 0x80 && eg < 0xF8 && eg == eb, "the blurred box blends into the background at its edge");
  CHECK(Pixel(&v, 170, 50) == 0xFFFF0000, "and is solid red inside");
}

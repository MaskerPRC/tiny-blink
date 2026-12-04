/* tiny_e2e - DevTools protocol tests (part 2): the debugger.
 *
 * When the page hits a breakpoint, `debugger;` or an exception the engine
 * runs a NESTED loop inside the command that triggered it, and only a
 * client that is serviced from inside that loop can resume the page. The
 * tests therefore drive every pause from the protocol event callback. */

#include "e2e_cdp.h"

using namespace E2E;

namespace {

/* value of a number in a Runtime.evaluate response: "value":N */
std::string Value(const std::string& msg) {
  const size_t at = msg.find("\"value\":");
  if (at == std::string::npos) return "";
  const size_t end = msg.find_first_not_of("-0123456789.", at + 8);
  return msg.substr(at + 8, end - at - 8);
}

struct Pause {
  std::string function;  // top call frame
  std::string reason;
  std::string timer;     // result of the "timer" probe (timers during a pause)
  std::string probe;     // Runtime.evaluate issued while paused (full message)
  std::string source;    // Debugger.getScriptSource of the top frame's script
  std::string frame;     // Debugger.evaluateOnCallFrame of the top frame
  unsigned banner = 0;   // "Paused in debugger" banner: message-box pixels on its line
  unsigned dim = 0;      // page pixel outside the banner while paused
  bool lists_breakpoint;
};

/* at every pause: record what the debugger sees, then run the scripted step */
struct Script {
  std::vector<Pause> pauses;
  std::vector<std::string> actions;  // one Debugger.* command per pause
  std::string probe;                 // expression evaluated at each pause
  std::string frame_expr;            // expression evaluated on the call frame
  bool want_source;
  Script() : want_source(false) {}
};

void Handler(Cdp* c, const std::string& msg) {
  Script* s = static_cast<Script*>(c->on_event_user);
  if (msg.find("\"method\":\"Debugger.paused\"") == std::string::npos) return;
  Pause p;
  p.function = StrField(msg, "functionName");
  p.reason = StrField(msg, "reason");
  p.lists_breakpoint = !s->actions.empty() && s->actions[0] == "resume-if-listed";
  if (!s->probe.empty())
    p.probe = c->Call("Runtime.evaluate", ("{\"expression\":\"" + s->probe + "\"}").c_str());
  if (!s->frame_expr.empty()) {
    const std::string frame = JsonRawString(msg, "callFrameId");
    if (!frame.empty())
      p.frame = c->Call("Debugger.evaluateOnCallFrame",
                         ("{\"callFrameId\":\"" + frame + "\",\"expression\":\"" + s->frame_expr + "\"}").c_str());
  }
  if (s->want_source) {
    const size_t loc = msg.find("\"location\":{\"scriptId\":\"");
    const std::string script = loc == std::string::npos ? "" : StrField(msg.substr(loc), "scriptId");
    if (!script.empty())
      p.source = c->Call("Debugger.getScriptSource", ("{\"scriptId\":\"" + script + "\"}").c_str());
  }
  if (s->actions.size() > s->pauses.size() && s->actions[s->pauses.size()] == "probe-timer") {
    /* does page script scheduled from the host keep running while paused? */
    p.timer = Js(static_cast<View*>(c->v), "'armed'");
    Js(static_cast<View*>(c->v), "window.__t=0;setTimeout(function(){window.__t=1;},50);'ok'");
    Pump(300);
    p.timer += "|" + Js(static_cast<View*>(c->v), "String(window.__t)");
    c->Send("Debugger.resume");
    s->pauses.push_back(p);
    return;
  }
  if (s->actions.size() > s->pauses.size() && s->actions[s->pauses.size()] == "probe-banner") {
    /* The "Paused in debugger" banner is the inspector overlay page: the
     * front-end shows it with Page.setOverlayMessage when DebuggerPaused
     * arrives; it must be laid out and painted over the frozen page while
     * the pause lasts */
    View* view = static_cast<View*>(c->v);
    c->Call("Page.setOverlayMessage", "{\"message\":\"Paused on a breakpoint\"}");
    Pump(80);
    Paint(view);
    /* the message box is rgb(255, 255, 194) on a dimmed page (rgba(0,0,0,0.31)
     * over white); count the box pixels on the banner's line (y 12..30) */
    int yellow = 0;
    for (int y = 12; y <= 30; ++y)
      for (int x = 0; x < view->width; ++x)
        if (Pixel(view, x, y) == 0xFFFFFFC2u) ++yellow;
    p.banner = yellow;
    p.dim = Pixel(view, 100, 100);
    /* the banner's own Resume button: the overlay page gets the click through
     * WebViewImpl::handleInputEvent and resumes the debugger itself (the
     * blue glyph sits at x~460 on the 800px line). No Debugger.resume is sent
     * here: the click alone must end the pause, or the test hangs. */
    Click(view, 464, 21);
    s->pauses.push_back(p);
    return;
  }
  s->pauses.push_back(p);
  if (s->pauses.size() <= s->actions.size())
    c->Send(s->actions[s->pauses.size() - 1].c_str());
  else
    c->Send("Debugger.resume");
}

/* run |script| in the page and wait for it to finish */
std::string Run(Cdp* c, const char* script) {
  return c->Call("Runtime.evaluate", ("{\"expression\":\"" + std::string(script) + "\"}").c_str());
}

}  // namespace

E2E_TEST(cdp_debugger) {
  View v(800, 600, 1.0, nullptr);
  Load(&v,
      "<script>\n"            /* line 0 */
      "function f(a){\n"      /* line 1 */
      "  var b=a+1;\n"        /* line 2 */
      "  window.__after=b;\n" /* line 3 */
      "  return b;\n"         /* line 4 */
      "}\n"
      "function inner(){window.__o=20;}\n"
      "</script>",
      "http://e2e.local/dbg.html");
  Cdp c(&v);
  c.Attach();
  CHECK(c.Ok(c.Call("Debugger.enable")), "Debugger.enable");
  CHECK(c.WaitEvent("Debugger.scriptParsed", 3000), "Debugger.scriptParsed reports the page script");
  {
    const int i = c.FindEvent("Debugger.scriptParsed");
    CHECK(i >= 0 && c.events[i].find("dbg.html") != std::string::npos, "script url is reported");
  }

  /* --- breakpoint: pause, inspect locals and source, resume --- */
  Script s;
  s.probe = "40+2";
  s.frame_expr = "a*10+'|'+b";
  s.want_source = true;
  s.actions.push_back("probe-banner");
  c.on_event_user = &s;
  c.on_event = &Handler;
  std::string r = c.Call("Debugger.setBreakpointByUrl",
                         R"json({"url":"http://e2e.local/dbg.html","lineNumber":3})json");
  CHECK(c.Ok(r) && r.find("\"breakpointId\"") != std::string::npos, "Debugger.setBreakpointByUrl");
  const std::string bp = StrField(r, "breakpointId");
  c.events.clear();
  r = Run(&c, "f(1)");
  CHECK_EQ(ToStr((int)s.pauses.size()), "1");
  if (s.pauses.size() == 1) {
    CHECK_EQ(s.pauses[0].function, "f");
    CHECK_EQ(s.pauses[0].reason, "other");  // a breakpoint hit
    CHECK_EQ(Value(s.pauses[0].probe), "42");  // answered while the page is paused
    CHECK(s.pauses[0].frame.find("\"value\":\"10|2\"") != std::string::npos,
          "locals can be evaluated on the paused call frame");
    CHECK(s.pauses[0].source.find("window.__after=b;") != std::string::npos, "script source is available to the debugger");
    /* the banner's message box is rgb(255, 255, 194), the page under it dimmed */
    CHECK(s.pauses[0].banner > 200, "the 'Paused in debugger' banner is painted over the frozen page");
    CHECK(s.pauses[0].dim == 0xFFB0B0B0u, "the paused page is dimmed under the banner");
  }
  {
    const int i = c.FindEvent("Debugger.paused");
    CHECK(i >= 0 && !bp.empty() && c.events[i].find(bp) != std::string::npos, "paused event lists the hit breakpoint");
  }
  CHECK(c.Ok(r) && r.find("\"value\":2") != std::string::npos, "the paused command completed after resume");
  CHECK_EQ(Js(&v, "window.__after"), "2");
  CHECK(c.FindEvent("Debugger.resumed") >= 0, "Debugger.resumed event");
  c.Call("Page.setOverlayMessage", "{}");  /* what the front-end sends on resume */
  Pump(80);
  Paint(&v);
  CHECK(Pixel(&v, 400, 21) == 0xFFFFFFFFu, "banner gone after resume");

  /* --- the `debugger;` statement + stepOver --- */
  s = Script();
  s.probe = "window.__s";
  s.actions.push_back("Debugger.stepOver");
  s.actions.push_back("Debugger.stepOver");
  s.actions.push_back("Debugger.resume");
  c.on_event_user = &s;
  r = Run(&c, "(function h(){window.__s=1;debugger;window.__s=2;window.__s=3;})()");
  CHECK(c.Ok(r), "script with a debugger statement completes");
  CHECK_EQ(ToStr((int)s.pauses.size()), "3");
  if (s.pauses.size() == 3) {
    CHECK_EQ(s.pauses[0].function, "h");
    CHECK_EQ(s.pauses[0].reason, "other");  // M49 reports a `debugger;` statement as "other"
    CHECK_EQ(Value(s.pauses[0].probe), "1");
    /* V8 4.9: the first step stops at `window.__s=2` before running it */
    CHECK_EQ(s.pauses[1].function, "h");
    CHECK_EQ(Value(s.pauses[1].probe), "1");
    CHECK_EQ(Value(s.pauses[2].probe), "2");
  }
  CHECK_EQ(Js(&v, "window.__s"), "3");

  /* --- stepInto descends into a call, stepOut climbs back --- */
  s = Script();
  s.probe = "(window.__o||0)";
  s.actions.push_back("Debugger.stepInto");  // -> the `inner();` statement
  s.actions.push_back("Debugger.stepInto");  // -> inside inner()
  s.actions.push_back("Debugger.stepOut");   // -> back in outer(), inner() finished
  s.actions.push_back("Debugger.resume");
  c.on_event_user = &s;
  r = Run(&c, "(function outer(){window.__o=10;debugger;inner();window.__o=30;return window.__o;})()");
  CHECK(c.Ok(r) && r.find("\"value\":30") != std::string::npos, "nested-call script completes");
  CHECK_EQ(ToStr((int)s.pauses.size()), "4");
  if (s.pauses.size() == 4) {
    CHECK_EQ(s.pauses[0].function, "outer");
    CHECK_EQ(Value(s.pauses[0].probe), "10");
    CHECK_EQ(s.pauses[1].function, "outer");  // stopped at inner(); before the call
    CHECK_EQ(Value(s.pauses[1].probe), "10");
    CHECK_EQ(s.pauses[2].function, "inner");
    CHECK_EQ(Value(s.pauses[2].probe), "10");  // stopped before inner's first statement
    CHECK_EQ(s.pauses[3].function, "outer");
    CHECK_EQ(Value(s.pauses[3].probe), "20");  // inner() finished
  }
  CHECK_EQ(Js(&v, "window.__o"), "30");

  /* --- stepOver runs a call to completion --- */
  s = Script();
  s.probe = "window.__o";
  s.actions.push_back("Debugger.stepOver");
  s.actions.push_back("Debugger.stepOver");
  s.actions.push_back("Debugger.resume");
  c.on_event_user = &s;
  r = Run(&c, "(function outer2(){window.__o=10;debugger;inner();window.__o=30;return window.__o;})()");
  CHECK(c.Ok(r) && r.find("\"value\":30") != std::string::npos, "stepOver script completes");
  CHECK_EQ(ToStr((int)s.pauses.size()), "3");
  if (s.pauses.size() == 3) {
    CHECK_EQ(Value(s.pauses[0].probe), "10");
    CHECK_EQ(Value(s.pauses[1].probe), "10");  // first step: stopped at inner(); before the call
    CHECK_EQ(Value(s.pauses[2].probe), "20");  // stepOver from there ran inner() completely
  }

  /* --- pause on uncaught exceptions (raised from a timer, not a command) --- */
  CHECK(c.Ok(c.Call("Debugger.setPauseOnExceptions", R"json({"state":"uncaught"})json")),
        "setPauseOnExceptions uncaught");
  s = Script();
  s.probe = "1+1";
  s.actions.push_back("Debugger.resume");
  c.on_event_user = &s;
  r = Run(&c, "setTimeout(function(){null.x;},0);'scheduled'");
  CHECK(c.Ok(r) && r.find("\"value\":\"scheduled\"") != std::string::npos, "the timer command completes");
  {
    const ULONGLONG start = GetTickCount64();
    while (s.pauses.empty() && GetTickCount64() - start < 4000) Pump(5);
  }
  CHECK_EQ(ToStr((int)s.pauses.size()), "1");
  if (s.pauses.size() == 1) {
    CHECK_EQ(s.pauses[0].reason, "exception");
    (void)0;
    CHECK_EQ(Value(s.pauses[0].probe), "2");
  }
  c.Call("Debugger.setPauseOnExceptions", R"json({"state":"none"})json");

  /* --- timers scheduled while paused: Blink fires the task, does the page
   * script run? (Chrome: no - the page is frozen until resume) --- */
  s = Script();
  s.actions.push_back("probe-timer");
  c.on_event_user = &s;
  r = Run(&c, "(function t(){window.__s=0;debugger;window.__s=1;})()");
  CHECK(c.Ok(r), "script with a probed pause completes");
  CHECK_EQ(ToStr((int)s.pauses.size()), "1");
  if (s.pauses.size() == 1)
    CHECK_EQ(s.pauses[0].timer, "armed|0");  // frozen while paused, as in Chrome
  CHECK(WaitJs(&v, "window.__t===1", 3000), "a timer scheduled during the pause fires after resume");

  /* --- removed breakpoints no longer hit --- */
  s = Script();
  s.actions.push_back("Debugger.resume");
  c.on_event_user = &s;
  CHECK(!bp.empty() && c.Ok(c.Call("Debugger.removeBreakpoint", "{\"breakpointId\":\"" + bp + "\"}")),
        "removeBreakpoint");
  r = Run(&c, "f(5)");
  CHECK(c.Ok(r) && r.find("\"value\":6") != std::string::npos, "f() runs after the breakpoint is removed");
  CHECK_EQ(ToStr((int)s.pauses.size()), "0");

  /* --- Debugger.pause: break on the next statement, from a timer --- */
  s = Script();
  s.actions.push_back("Debugger.resume");
  c.on_event_user = &s;
  c.Call("Debugger.pause");
  r = Run(&c, "7*3");
  CHECK(c.Ok(r) && r.find("\"value\":21") != std::string::npos, "evaluate after Debugger.pause completes");
  CHECK_EQ(ToStr((int)s.pauses.size()), "1");
  c.on_event = nullptr;
  c.Detach();
}

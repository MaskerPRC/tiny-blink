/* tiny_e2e - DevTools protocol tests (part 1): CDP through the host callback
 * API - runtime, DOM, CSS, emulation, profiler, two clients, event streams. */

#include "e2e_cdp.h"

using namespace E2E;

/* --------------------------------------------------------------- CDP basics */

E2E_TEST(cdp_runtime_dom_css) {
  View v(800, 600, 1.0, nullptr);
  Load(&v,
      "<div id=x style='position:absolute;left:10px;top:20px;width:100px;height:30px;"
      "color:rgb(10, 20, 30)'>hi</div><p id=y>yo</p>");
  Cdp c(&v);
  c.Attach();
  std::string r = c.Call("Runtime.evaluate", R"json({"expression":"6*7"})json");
  CHECK(c.Ok(r) && r.find("\"value\":42") != std::string::npos, "Runtime.evaluate returns typed results");
  r = c.Call("Runtime.evaluate", R"json({"expression":"({a:1,b:'x'})","returnByValue":true})json");
  CHECK(c.Ok(r) && r.find(R"json("value":{"a":1,"b":"x"})json") != std::string::npos,
        "Runtime.evaluate returnByValue");
  r = c.Call("Runtime.evaluate", R"json({"expression":"throw new Error('boom')"})json");
  CHECK(r.find("\"exceptionDetails\"") != std::string::npos && r.find("boom") != std::string::npos,
        "exceptions come back as exceptionDetails");
  r = c.Call("Runtime.evaluate", R"json({"expression":"notjson"})json");
  CHECK(!c.Ok(r), "an invalid expression yields an error response");
  r = c.Call("No.such.method");
  CHECK(!c.Ok(r) && r.find("-32601") != std::string::npos, "unknown methods yield a JSON-RPC error");
  r = c.Call("Garbage");
  CHECK(!r.empty(), "malformed input gets an answer instead of a hang");

  /* M49's DOM.getDocument takes no depth: two levels come back and the
   * front-end pulls deeper ones with requestChildNodes (setChildNodes event) */
  r = c.Call("DOM.getDocument");
  CHECK(c.Ok(r) && r.find("\"nodeName\":\"#document\"") != std::string::npos &&
            r.find("\"nodeName\":\"HTML\"") != std::string::npos &&
            r.find("\"nodeName\":\"BODY\"") != std::string::npos,
        "DOM.getDocument returns the document tree");
  const int doc_id = NumAfter(r, "\"root\":", "nodeId");
  CHECK(doc_id > 0, "document root has a node id");
  if (doc_id > 0) {
    r = c.Call("DOM.querySelector", "{\"nodeId\":" + ToStr(doc_id) + ",\"selector\":\"body\"}");
    const int body_id = c.Ok(r) ? NumAfter(r, "\"result\":", "nodeId") : 0;
    CHECK(body_id > 0, "DOM.querySelector finds the body");
    c.events.clear();
    CHECK(c.Ok(c.Call("DOM.requestChildNodes", "{\"nodeId\":" + ToStr(body_id) + ",\"depth\":1}")),
          "DOM.requestChildNodes");
    const bool pushed = c.WaitEvent("DOM.setChildNodes", 3000);
    const int ev = c.FindEvent("DOM.setChildNodes");
    CHECK(pushed && ev >= 0 && c.events[ev].find("\"nodeName\":\"DIV\"") != std::string::npos,
          "DOM.setChildNodes delivers the body's children");
  }
  int x_id = 0;
  if (doc_id > 0) {
    r = c.Call("DOM.querySelector", "{\"nodeId\":" + ToStr(doc_id) + ",\"selector\":\"#x\"}");
    x_id = c.Ok(r) ? NumAfter(r, "\"result\":", "nodeId") : 0;
  }
  CHECK(x_id > 0, "DOM.querySelector finds the element");
  if (x_id > 0) {
    r = c.Call("DOM.getBoxModel", "{\"nodeId\":" + ToStr(x_id) + "}");
    /* content quad: [x1,y1, x2,y2, x2,y3, x1,y3] in CSS px */
    CHECK(r.find("\"content\":[10,20,110,20,110,50,10,50]") != std::string::npos,
          "DOM.getBoxModel reports layout geometry");
    r = c.Call("DOM.getOuterHTML", "{\"nodeId\":" + ToStr(x_id) + "}");
    CHECK(JsonText(r).find("<div id=\"x\"") != std::string::npos, "DOM.getOuterHTML");
    CHECK(c.Ok(c.Call("CSS.enable")), "CSS.enable");
    r = c.Call("CSS.getComputedStyleForNode", "{\"nodeId\":" + ToStr(x_id) + "}");
    /* computedStyle is a [{name, value}] array */
    CHECK(c.Ok(r) && r.find("\"name\":\"color\",\"value\":\"rgb(10, 20, 30)\"") != std::string::npos &&
              r.find("\"name\":\"width\",\"value\":\"100px\"") != std::string::npos,
          "CSS.getComputedStyleForNode reports computed style");
    CHECK(c.Ok(c.Call("DOM.setAttributeValue",
                      "{\"nodeId\":" + ToStr(x_id) + ",\"name\":\"data-k\",\"value\":\"v\"}")),
          "DOM.setAttributeValue");
    CHECK_EQ(Js(&v, "document.getElementById('x').getAttribute('data-k')"), "v");
    CHECK(c.Ok(c.Call("DOM.removeAttribute", "{\"nodeId\":" + ToStr(x_id) + ",\"name\":\"data-k\"}")),
          "DOM.removeAttribute");
    CHECK(c.Ok(c.Call("DOM.removeNode", "{\"nodeId\":" + ToStr(x_id) + "}")), "DOM.removeNode");
    CHECK_EQ(Js(&v, "document.getElementById('x')"), "null");
  }
  CHECK(c.Ok(c.Call("DOM.highlightRect", R"json({"x":0,"y":0,"width":50,"height":50})json")),
        "DOM.highlightRect is accepted");
  CHECK(c.Ok(c.Call("DOM.setInspectMode",
                    R"json({"mode":"searchForNode","highlightConfig":{"showInfo":true}})json")),
        "DOM.setInspectMode is accepted");
  CHECK(c.Ok(c.Call("DOM.setInspectMode", R"json({"mode":"none"})json")), "inspect mode off");

  /* viewport emulation */
  r = c.Call("Emulation.setDeviceMetricsOverride",
             R"json({"width":333,"height":222,"deviceScaleFactor":1,"mobile":false})json");
  CHECK(c.Ok(r), "Emulation.setDeviceMetricsOverride");
  Pump(150);
  CHECK_EQ(Js(&v, "innerWidth"), "333");
  CHECK_EQ(Js(&v, "innerHeight"), "222");
  c.Call("Emulation.clearDeviceMetricsOverride");
  Pump(150);
  CHECK_EQ(Js(&v, "innerWidth"), "800");

  r = c.Call("Page.getNavigationHistory");
  CHECK(c.Ok(r) && r.find("\"currentIndex\":0") != std::string::npos, "Page.getNavigationHistory");
  r = c.Call("Page.captureScreenshot");
  CHECK(c.Ok(r) && r.find("\"data\":\"iVBORw0KGgo") != std::string::npos,
        "Page.captureScreenshot returns a PNG");

  CHECK(c.Ok(c.Call("Profiler.enable")), "Profiler.enable");
  c.Call("Profiler.setSamplingInterval", R"json({"interval":100})json");
  CHECK(c.Ok(c.Call("Profiler.start")), "Profiler.start");
  {
    const ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < 300) {
      Js(&v, "(function(){var s=0;for(var i=0;i<20000;i++)s+=i;return s;})()");
      Pump(5);
    }
  }
  r = c.Call("Profiler.stop");
  /* M49 profile: a call tree under "head" plus the sample id list */
  CHECK(c.Ok(r) && r.find("\"head\"") != std::string::npos && r.find("\"samples\"") != std::string::npos &&
            r.find("\"functionName\"") != std::string::npos,
        "CPU profile has a call tree and samples");
  CHECK(c.Ok(c.Call("HeapProfiler.collectGarbage")), "HeapProfiler.collectGarbage");

  /* two clients at once get their own answers */
  Cdp c2(&v);
  c2.Attach();
  const int id2 = c2.Send("Runtime.evaluate", R"json({"expression":"1+1"})json");
  CHECK(c2.Ok(c2.WaitResult(id2)) && c2.WaitResult(id2).find("\"value\":2") != std::string::npos,
        "a second client gets its own answers");
  const int id1 = c.Send("Runtime.evaluate", R"json({"expression":"2+2"})json");
  CHECK(c.Ok(c.WaitResult(id1)) && c.WaitResult(id1).find("\"value\":4") != std::string::npos,
        "the first client still gets its own answers");
  /* events reach both */
  c.events.clear();
  c2.events.clear();
  CHECK(c.Ok(c.Call("Console.enable")), "Console.enable");
  CHECK(c2.Ok(c2.Call("Console.enable")), "Console.enable (second client)");
  c.events.clear();
  c2.events.clear();
  Js(&v, "console.log('both');");
  CHECK(c.WaitEvent("Console.messageAdded", 3000), "events reach the first client");
  CHECK(c2.WaitEvent("Console.messageAdded", 3000), "events reach the second client");
  c2.Detach();
}

/* ------------------------------------------------------- CDP event streams */

E2E_TEST(cdp_events) {
  View v(800, 600, 1.0, nullptr);
  Load(&v, "<p>events</p>");
  Cdp c(&v);
  c.Attach();
  CHECK(c.Ok(c.Call("Runtime.enable")), "Runtime.enable");
  CHECK(c.Ok(c.Call("Console.enable")), "Console.enable");
  CHECK(c.Ok(c.Call("Page.enable")), "Page.enable");
  CHECK(c.Ok(c.Call("Network.enable")), "Network.enable");
  CHECK(c.Ok(c.Call("DOM.enable")), "DOM.enable");
  c.events.clear();
  /* the engine must push events by itself: no command may be needed to
   * flush them (the DevTools agent observes every task on our pump) */
  /* M49 reports console activity as Console.messageAdded (level log/warning/error);
   * Runtime.consoleAPICalled / exceptionThrown only exist in later protocols */
  Js(&v, "console.log('hello from page');console.warn('warned');");
  CHECK(c.WaitEventWith("Console.messageAdded", "hello from page", 3000), "console.log is pushed");
  CHECK(c.WaitEventWith("Console.messageAdded", "warned", 3000), "console.warn is pushed");
  {
    const int i = c.FindEvent("Console.messageAdded");
    CHECK(i >= 0 && c.events[i].find("\"level\":\"log\"") != std::string::npos, "console.log carries level log");
  }
  c.events.clear();
  Js(&v, "setTimeout(function(){null.x;},0);");
  CHECK(c.WaitEventWith("Console.messageAdded", "\"level\":\"error\"", 3000),
        "an uncaught exception is pushed as an error message");

  /* network events for a subresource */
  c.events.clear();
  Js(&v, "var i=new Image();i.onload=function(){window.__img=1;};i.src='" + std::string(kServer) +
             "/target?img=1';");
  CHECK(c.WaitEvent("Network.requestWillBeSent", 8000), "Network.requestWillBeSent");
  CHECK(c.WaitEvent("Network.responseReceived", 8000), "Network.responseReceived");
  CHECK(c.WaitEvent("Network.loadingFinished", 8000), "Network.loadingFinished");
  {
    const int i = c.FindEvent("Network.responseReceived");
    CHECK(i >= 0 && c.events[i].find("\"status\":200") != std::string::npos, "response carries the status");
  }
  /* the body of a finished request */
  c.events.clear();
  Js(&v, "var x=new XMLHttpRequest();x.open('GET','" + std::string(kServer) + "/target?b=1');x.send();");
  CHECK(c.WaitEvent("Network.loadingFinished", 8000), "XHR finished");
  {
    const int i = c.FindEvent("Network.requestWillBeSent");
    const std::string req = StrField(i >= 0 ? c.events[i] : "", "requestId");
    CHECK(!req.empty(), "requestId of the XHR");
    if (!req.empty()) {
      const std::string r = c.Call("Network.getResponseBody", "{\"requestId\":\"" + req + "\"}");
      CHECK(c.Ok(r) && r.find("\"body\":\"target\"") != std::string::npos, "Network.getResponseBody returns the body");
    }
  }
  /* a failed resource is reported */
  c.events.clear();
  Js(&v, "var i2=new Image();i2.src='" + std::string(kServer) + "/status?code=404&x=1';");
  /* a 404 is an HTTP response, not a network failure: Blink logs it */
  CHECK(c.WaitEventWith("Console.messageAdded", "404", 8000), "a 404 subresource is reported in the console");

  /* page lifecycle */
  c.events.clear();
  Load(&v, "<p>second</p>", "http://e2e.local/second.html");
  CHECK(c.FindEvent("Page.frameStartedLoading") >= 0 && c.FindEvent("Page.frameStoppedLoading") >= 0,
        "frame load lifecycle events");
  CHECK(c.FindEvent("Page.frameNavigated") >= 0, "Page.frameNavigated on navigation");
  CHECK(c.FindEvent("Page.loadEventFired") >= 0, "Page.loadEventFired");
  /* DOM mutations as events - only for nodes the front-end has pulled, and the
   * navigation above replaced the document: request the tree again */
  std::string r2 = c.Call("DOM.getDocument");
  const int doc2 = c.Ok(r2) ? NumAfter(r2, "\"root\":", "nodeId") : 0;
  r2 = c.Call("DOM.querySelector", "{\"nodeId\":" + ToStr(doc2) + ",\"selector\":\"body\"}");
  const int body2 = c.Ok(r2) ? NumAfter(r2, "\"result\":", "nodeId") : 0;
  CHECK(body2 > 0, "body node id after the navigation");
  c.Call("DOM.requestChildNodes", "{\"nodeId\":" + ToStr(body2) + ",\"depth\":1}");
  c.events.clear();
  Js(&v, "var d=document.createElement('div');d.id='added';document.body.appendChild(d);");
  CHECK(c.WaitEvent("DOM.childNodeInserted", 3000), "DOM.childNodeInserted");
  c.events.clear();
  Js(&v, "document.getElementById('added').setAttribute('title','t');");
  CHECK(c.WaitEvent("DOM.attributeModified", 3000), "DOM.attributeModified");
  const std::string r = c.Call("Runtime.evaluate", R"json({"expression":"2+3"})json");
  CHECK(c.Ok(r) && r.find("\"value\":5") != std::string::npos, "protocol still answers after navigation");
}

/* --------------------------------------------------------------- helpers */

/* value of a string field: "field":"value" (no escapes inside) */
std::string StrField(const std::string& json, const char* field) {
  const std::string needle = std::string("\"") + field + "\":\"";
  const size_t at = json.find(needle);
  if (at == std::string::npos) return "";
  const size_t end = json.find('"', at + needle.size());
  return json.substr(at + needle.size(), end - at - needle.size());
}

/* integer value of the first "field":N at or after |anchor| */
int NumAfter(const std::string& json, const char* anchor, const char* field) {
  const size_t a = json.find(anchor);
  if (a == std::string::npos) return -1;
  return Num(json.substr(a), field);
}

/* ------------------------------------------------------ highlight / inspect */

/* Chrome draws the DevTools highlight (inspect mode, Elements panel "show
 * highlight") through a composited overlay page. tiny paints that page itself
 * on top of the view; these checks pin the colours that end up in the buffer. */
/* M49 protocol: the colours are DOM.RGBA objects (a CSS string would be
 * ignored and every box would be painted transparent) */
static const char kSolidHighlight[] =
    R"json({"showInfo":false,"showRulers":false,"contentColor":{"r":255,"g":0,"b":0,"a":1},"paddingColor":{"r":0,"g":0,"b":255,"a":1},"borderColor":{"r":0,"g":255,"b":0,"a":1},"marginColor":{"r":0,"g":0,"b":0,"a":1}})json";

E2E_TEST(inspect_highlight) {
  View v(400, 300, 1.0, nullptr);
  Load(&v,
      "<div id=a style='position:absolute;left:20px;top:30px;width:100px;height:60px;background:#0a0'></div>"
      "<div id=b style='position:absolute;left:220px;top:160px;width:80px;height:50px;background:#00f'></div>");
  Cdp c(&v);
  c.Attach();
  Paint(&v);
  const unsigned green = Pixel(&v, 70, 60), blue = Pixel(&v, 260, 185);
  CHECK(green == 0xFF00AA00, "#a is painted green");
  CHECK(blue == 0xFF0000FF, "#b is painted blue");

  /* Elements panel: DOM.highlightNode paints the node */
  c.Call("DOM.getDocument");
  const std::string ra = c.Call("DOM.querySelector", "{\"nodeId\":1,\"selector\":\"#a\"}");
  const int a_id = NumAfter(ra, "\"result\":", "nodeId");
  CHECK(a_id > 0, "node id of #a");
  CHECK(c.Ok(c.Call("DOM.highlightNode", "{\"nodeId\":" + ToStr(a_id) +
                                     ",\"highlightConfig\":" + kSolidHighlight + "}")),
        "DOM.highlightNode");
  Pump(60);
  Paint(&v);
  CHECK(Pixel(&v, 70, 60) == 0xFFFF0000, "DOM.highlightNode covers #a with the highlight colour");
  c.Call("DOM.hideHighlight");
  Pump(60);
  Paint(&v);
  CHECK(Pixel(&v, 70, 60) == green, "DOM.hideHighlight restores #a");

  /* inspect mode: the hovered node is highlighted, and it follows the mouse */
  CHECK(c.Ok(c.Call("DOM.setInspectMode",
                    std::string("{\"mode\":\"searchForNode\",\"highlightConfig\":") + kSolidHighlight + "}")),
        "DOM.setInspectMode searchForNode");
  Move(&v, 70, 60);
  Paint(&v);
  CHECK(Pixel(&v, 70, 60) == 0xFFFF0000, "hovering #a in inspect mode highlights it");
  CHECK(Pixel(&v, 260, 185) == blue, "#b is not highlighted while #a is hovered");
  Move(&v, 260, 185);
  Paint(&v);
  CHECK(Pixel(&v, 260, 185) == 0xFFFF0000, "the highlight follows the mouse to #b");
  CHECK(Pixel(&v, 70, 60) == green, "#a is un-highlighted again");
  /* a click picks the node for the front-end */
  c.events.clear();
  Click(&v, 260, 185);
  {
    const int i = c.FindEvent("DOM.inspectNodeRequested");
    CHECK(i >= 0, "clicking in inspect mode emits DOM.inspectNodeRequested");
    if (i >= 0) {
      const std::string id = StrField(c.events[i], "nodeId");
      const std::string rb = c.Call("DOM.querySelector", "{\"nodeId\":1,\"selector\":\"#b\"}");
      CHECK_EQ(id, StrField(rb, "nodeId"));
    }
  }
  /* leaving inspect mode clears the highlight */
  CHECK(c.Ok(c.Call("DOM.setInspectMode", R"json({"mode":"none"})json")), "inspect mode off");
  Move(&v, 260, 185);
  Paint(&v);
  CHECK(Pixel(&v, 260, 185) == blue, "no highlight outside inspect mode");
}

E2E_TEST(inspect_highlight_hidpi) {
  /* the overlay page is laid out in CSS px and scaled to the device buffer */
  View v(400, 300, 2.0, nullptr);
  Load(&v,
      "<div id=a style='position:absolute;left:20px;top:30px;width:100px;height:60px;background:#0a0'></div>");
  Cdp c(&v);
  c.Attach();
  c.Call("DOM.getDocument");
  c.Call("DOM.setInspectMode", std::string("{\"mode\":\"searchForNode\",\"highlightConfig\":") + kSolidHighlight + "}");
  Move(&v, 70, 60);
  Paint(&v);
  CHECK(Pixel(&v, 70, 60) == 0xFFFF0000, "highlight at device scale 2 lands on the element");
  CHECK(Pixel(&v, 150, 60) == 0xFFFFFFFF, "and ends where the element ends (CSS px -> device px)");
}

/* 2D canvases reach the pixel buffer (both the fillRect and the path routes);
 * the inspector overlay page is itself a <canvas>, so this guards the
 * highlight too */
E2E_TEST(canvas_paint) {
  View v(200, 100, 1.0, nullptr);
  Load(&v,
      "<canvas id=c width=100 height=50 style='position:absolute;left:0;top:0'></canvas>"
      "<canvas id=d width=100 height=50 style='position:absolute;left:100px;top:0'></canvas>"
      "<script>"
      "var x=document.getElementById('c').getContext('2d');x.fillStyle='#f00';x.fillRect(0,0,100,50);"
      "var y=document.getElementById('d').getContext('2d');y.fillStyle='#0f0';y.beginPath();y.rect(0,0,100,50);y.fill();"
      "</script>");
  CHECK_EQ(Js(&v, "(function(){var p=document.getElementById('c').getContext('2d').getImageData(50,25,1,1).data;return p[0]+','+p[1]+','+p[2]+','+p[3]})()"),
           "255,0,0,255");
  Paint(&v);
  CHECK(Pixel(&v, 50, 25) == 0xFFFF0000, "fillRect canvas paints red");
  CHECK(Pixel(&v, 150, 25) == 0xFF00FF00, "path fill canvas paints green");
  CHECK(Pixel(&v, 50, 80) == 0xFFFFFFFF, "outside the canvases the page background shows");
}

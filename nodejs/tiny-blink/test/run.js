/* Binding tests for the Node.js addon: everything the kernel can do is
 * already covered by the C++ E2E suite (src/examples/e2e_*.cc); this checks
 * the JS side of the fence - marshalling, events, promises, input, CDP.
 *
 *   node test/run.js        (no network: data: URLs only)
 */
'use strict';
const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const zlib = require('zlib');
const tiny = require('..');

const tests = [];
function test(name, fn) { tests.push([name, fn]); }
const settle = (ms = 60) => new Promise((r) => setTimeout(r, ms));  // let the pump run

const DATA = (html) => 'data:text/html;charset=utf-8,' + encodeURIComponent(html);

/* one RGBA pixel out of a PNG the kernel encoded (8-bit RGB/RGBA, no interlace) */
function pngPixel(png, x, y) {
  let p = 8, w = 0, colorType = 0;
  const idat = [];
  while (p < png.length) {
    const len = png.readUInt32BE(p), type = png.toString('latin1', p + 4, p + 8);
    const data = png.subarray(p + 8, p + 8 + len);
    if (type === 'IHDR') { w = data.readUInt32BE(0); colorType = data[9]; }
    if (type === 'IDAT') idat.push(data);
    p += 12 + len;
  }
  const bpp = colorType === 6 ? 4 : 3;
  const raw = zlib.inflateSync(Buffer.concat(idat));
  const stride = w * bpp;
  const row = Buffer.alloc(stride), prev = Buffer.alloc(stride);
  for (let y0 = 0; y0 <= y; y0++) {
    const filter = raw[y0 * (stride + 1)];
    raw.copy(row, 0, y0 * (stride + 1) + 1, (y0 + 1) * (stride + 1));
    for (let i = 0; i < stride; i++) {
      const a = i >= bpp ? row[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
      if (filter === 1) row[i] += a;
      else if (filter === 2) row[i] += b;
      else if (filter === 3) row[i] += (a + b) >> 1;
      else if (filter === 4) {
        const pa = Math.abs(b - c), pb = Math.abs(a - c), pc = Math.abs(a + b - 2 * c);
        row[i] += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
      }
    }
    row.copy(prev);
  }
  return [...row.subarray(x * bpp, x * bpp + bpp)];
}

// the kernel cannot be re-initialized after shutdown (M49 Blink), so the
// whole file runs with remote debugging on and the default-off check runs in
// a child process
tiny.init({ remoteDebuggingPort: 0, headless: true });  // headless: windows stay hidden

test('version', () => {
  assert.strictEqual(tiny.version.major, 0);
  assert.strictEqual(typeof tiny.version.tag, 'string');
  assert.ok(tiny.version.nodeApi >= 8);
});

test('remote debugging: off unless asked (child process)', async () => {
  const { execFileSync } = require('child_process');
  const out = execFileSync(process.execPath, ['-e', "const t = require('" + path.join(__dirname, '..').replace(/\\/g, '/') + "'); console.log(JSON.stringify([t.remoteDebuggingAddress(), process.version]));"],
    { encoding: 'utf8' });
  assert.strictEqual(JSON.parse(out)[0], null);
});

test('view: load data URL, title/url/loading events', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  const events = [];
  view.on('title', (t) => events.push('title:' + t));
  view.on('url', (u) => events.push('url:' + u.slice(0, 14)));
  view.on('loading', (s) => events.push('loading:' + s));
  await view.load(DATA('<title>hello &amp; bye</title><p>ok'));
  assert.strictEqual(view.title, 'hello & bye');
  assert.ok(view.url.startsWith('data:text/html'));
  assert.ok(events.includes('title:hello & bye'));
  assert.ok(events.includes('loading:2'), 'DONE reported');
  assert.strictEqual(view.loadingState, tiny.LOAD.DONE);
  view.close();
});

test('view: loadHTML + eval + exceptions', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  await view.loadHTML('<!doctype html><title>t</title><div id="d" data-x="7">text</div>');
  assert.strictEqual(view.eval('1 + 1'), 2);
  assert.strictEqual(view.eval('document.getElementById("d").textContent'), 'text');
  assert.strictEqual(view.eval('undefined'), undefined);
  assert.strictEqual(view.eval('({ a: [1, 2], b: "x" }).a[1]'), 2);
  assert.strictEqual(view.eval('"中文 é"'), '中文 é');
  assert.throws(() => view.eval('nope.is()'), /nope/);
  view.close();
});

test('view: page console -> event', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  const logs = [];
  view.on('console', (level, text, source, line) => logs.push([level, text, line]));
  await view.loadHTML('<script>console.log("a", 1); console.error("b"); console.warn(42)</script>');
  await settle();
  view.tick();
  assert.deepStrictEqual(logs.map((l) => l[0] + ':' + l[1]), ['1:a 1', '3:b', '2:42']);
  assert.ok(logs[0][2] > 0, 'line number');
  view.close();
});

test('view: bind - page calls node synchronously', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  const seen = [];
  view.bind('echo', (a, b) => { seen.push([a, b]); return { sum: a + b }; });
  view.bind('nothing', () => {});
  await view.loadHTML('<script>window.r1 = JSON.stringify(echo(2, 3)); window.r2 = String(nothing(1));</script>');
  assert.deepStrictEqual(seen, [[2, 3]]);
  assert.strictEqual(view.eval('window.r1'), '{"sum":5}');
  assert.strictEqual(view.eval('window.r2'), 'undefined');
  view.close();
});

test('view: bind - one argument is not wrapped in an array', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  const seen = [];
  view.bind('one', (x) => { seen.push(x); return x; });
  view.bind('many', (...args) => { seen.push(args); });
  await view.loadHTML('<script>window.r = [one("s"), one(42), one([1, 2]), one({ a: 1 })]; many(1, "two", null, true);</script>');
  assert.deepStrictEqual(seen, ['s', 42, [1, 2], { a: 1 }, [1, 'two', null, true]]);
  assert.deepStrictEqual(view.eval('window.r'), [['s'], [42], [[1, 2]], [{ a: 1 }]].map((a) => a[0]));
  view.close();
});

test('view: bind survives reload', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  let calls = 0;
  view.bind('ping', () => { calls++; });
  await view.loadHTML('<script>ping()</script>');
  await view.loadHTML('<script>ping()</script>');
  assert.strictEqual(calls, 2);
  view.close();
});

test('input: mouse click / move / hover', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  await view.loadHTML(`<style>#b { position: absolute; left: 100px; top: 50px; width: 40px; height: 20px; background: #00f; }
    #b:hover { background: #f00; }</style><div id="b"></div><script>
    window.log = []; var b = document.getElementById('b');
    b.onclick = function (e) { log.push('click:' + e.clientX + ',' + e.clientY); };
    b.onmousedown = function (e) { log.push('down:' + e.button); };
    b.onmouseup = function (e) { log.push('up:' + e.button); };
    document.onmousemove = function (e) { log.push('move:' + e.clientX); };</script>`);
  view.moveMouse(10, 10);
  view.moveMouse(120, 60);
  view.click(120, 60);
  view.tick();
  assert.deepStrictEqual(view.eval('window.log'), ['move:10', 'move:120', 'down:0', 'up:0', 'click:120,60']);
  // hover style applied on paint: blue -> red
  const s = view.deviceScaleFactor;
  const px = (frame, x, y) => { const i = (Math.round(y * s) * frame.stride + Math.round(x * s) * 4); return [frame.data[i + 2], frame.data[i + 1], frame.data[i]]; };
  view.moveMouse(10, 10); view.tick();
  assert.deepStrictEqual(px(view.paint(), 120, 60), [0, 0, 255]);
  view.moveMouse(120, 60); view.tick();
  assert.deepStrictEqual(px(view.paint(), 120, 60), [255, 0, 0]);
  view.mouseLeave();
  view.close();
});

test('input: focus, typeText (bmp + surrogate pair), press Enter', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  await view.loadHTML(`<input id="i"><script>
    window.log = []; var i = document.getElementById('i');
    i.onkeydown = function (e) { log.push('kd:' + e.key + ':' + e.keyCode); };
    i.oninput = function () { log.push('input:' + i.value); };
    document.body.onfocusin = function () { log.push('focusin:' + document.activeElement.id); };</script>`);
  view.focus(true);  // the window has focus
  view.eval('document.getElementById("i").focus()');
  view.click(20, 12);  // into the input (body margin is 8px)
  view.tick();
  assert.strictEqual(view.eval('document.activeElement.id'), 'i');
  assert.strictEqual(view.textInputType, 1);
  view.typeText('héllo 😀');
  view.press('ENTER');
  view.tick();
  assert.strictEqual(view.eval('document.getElementById("i").value'), 'héllo 😀');
  assert.deepStrictEqual(view.eval('window.log'), [
    'input:h', 'input:hé', 'input:hél', 'input:héll', 'input:héllo', 'input:héllo ', 'input:héllo 😀', 'kd:Enter:13',
  ]);
  view.close();
});

test('paint: BGRA buffer, device scale, dirty rect, PNG', async () => {
  const view = new tiny.View({ width: 200, height: 100, deviceScaleFactor: 2 });
  await view.loadHTML('<style>html,body{margin:0;background:#fff}#r{position:absolute;left:10px;top:20px;width:30px;height:40px;background:#f00}</style><div id="r"></div>');
  const f = view.paint();
  assert.strictEqual(f.width, 400);
  assert.strictEqual(f.height, 200);
  assert.strictEqual(f.stride, 1600);
  assert.ok(Buffer.isBuffer(f.data) && f.data.length === 400 * 200 * 4);
  const px = (x, y) => { const i = y * f.stride + x * 4; return [f.data[i + 2], f.data[i + 1], f.data[i]]; };
  assert.deepStrictEqual(px(40, 60), [255, 0, 0], 'red in CSS px (20,30) -> device (40,60)');
  assert.deepStrictEqual(px(300, 20), [255, 255, 255]);
  assert.deepStrictEqual(f.dirty, [0, 0, 400, 200]);
  const f2 = view.paint();
  assert.strictEqual(f2.data, f.data, 'the Buffer is reused between paints');
  const png = view.toPNG();
  assert.deepStrictEqual([...png.subarray(0, 8)], [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
  assert.strictEqual(png.readUInt32BE(16), 400);
  assert.strictEqual(png.readUInt32BE(20), 200);
  const file = path.join(os.tmpdir(), 'tiny-blink-test.png');
  fs.writeFileSync(file, png);
  assert.ok(fs.statSync(file).size > 200);
  assert.strictEqual(view.width, 200);
  view.close();
});

test('view: resize', async () => {
  const view = new tiny.View({ width: 200, height: 100 });
  await view.loadHTML('<div id="d">x</div>');
  view.resize(333, 111);
  assert.strictEqual(view.width, 333);
  assert.strictEqual(view.height, 111);
  assert.strictEqual(view.paint().width, Math.round(333 * view.deviceScaleFactor));
  view.close();
});

test('cdp: send/resolve, protocol events, error rejection', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  const cdp = view.devtools();
  assert.strictEqual(view.devtools(), cdp, 'one session per view');
  const consoleEvents = [];
  cdp.on('Runtime.consoleAPICalled', (p) => consoleEvents.push(p.args.map((a) => a.value)));
  await cdp.send('Runtime.enable');
  await cdp.send('Log.enable').catch(() => {});  // Log domain may not exist in M49's protocol - fine either way
  const r = await cdp.send('Runtime.evaluate', { expression: '2 + 3', returnByValue: true });
  assert.strictEqual(r.result.value, 5);
  await cdp.send('Page.enable');
  await view.loadHTML('<script>console.log("via cdp", 7)</script>');
  await settle();
  view.tick();
  assert.deepStrictEqual(consoleEvents.find((e) => e[0] === 'via cdp'), ['via cdp', 7]);
  const doc = await cdp.send('DOM.getDocument', { depth: 0 });
  assert.strictEqual(doc.root.nodeName, '#document');
  const shot = await cdp.send('Page.captureScreenshot', { format: 'png' });
  assert.ok(shot.data && shot.data.length > 100, 'screenshot data');
  await assert.rejects(() => cdp.send('No.suchMethod'), (err) => err.code === -32601 && err.method === 'No.suchMethod');
  await assert.rejects(() => cdp.send('DOM.querySelector', { nodeId: 999999, selector: 'a' }), (err) => /nodeId|not found|Could not/i.test(err.message));
  cdp.detach();
  assert.strictEqual(cdp.attached, false);
  view.close();
});

test('cdp: network timing through the protocol', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  const cdp = view.devtools();
  const requests = [];
  cdp.on('Network.requestWillBeSent', (p) => requests.push(p.request.url));
  await cdp.send('Network.enable');
  await view.load(DATA('<title>n</title>hi'));
  await settle();
  view.tick();
  assert.ok(requests.some((u) => u.startsWith('data:text/html')), 'request seen');
  view.close();
});

test('tooltip event', async () => {
  const view = new tiny.View({ width: 320, height: 200 });
  await view.loadHTML('<div title="tip text" style="position:absolute;left:0;top:0;width:100px;height:20px">x</div>');
  view.moveMouse(10, 10);
  view.tick();
  // Blink asks the client for tooltip text after a hover delay
  for (let i = 0; i < 100 && view.tooltip === null; i++) { view.tick(); await new Promise((r) => setTimeout(r, 30)); }
  assert.strictEqual(view.tooltip, 'tip text');
  view.close();
});

test('remote debugging: address, target list over HTTP, view url', async () => {
  const addr = tiny.remoteDebuggingAddress();
  assert.ok(/^127\.0\.0\.1:\d+$/.test(addr), 'address: ' + addr);
  const view = new tiny.View({ width: 100, height: 100 });
  const url = view.remoteDebuggingUrl();
  assert.ok(url.startsWith('ws://' + addr + '/devtools/page/'));
  const res = await fetch('http://' + addr + '/json/list');
  const list = await res.json();
  const me = list.find((t) => t.webSocketDebuggerUrl === url);
  assert.ok(me && me.type === 'page', 'this view is listed');
  const version = await (await fetch('http://' + addr + '/json/version')).json();
  assert.ok(/WebKit/i.test(version['User-Agent']) || version.Browser, 'protocol version endpoint');
  view.close();
});

test('close: a closed view rejects calls and is reported closed', async () => {
  const view = new tiny.View({ width: 100, height: 100 });
  let closed = false;
  view.on('closed', () => { closed = true; });
  await view.loadHTML('<title>x</title>');
  view.close();
  assert.strictEqual(view.isClosed, true);
  assert.strictEqual(closed, true);
  assert.throws(() => view.eval('1'), /closed/);
  assert.throws(() => view.load('about:blank'), /closed/);
  view.close();  // idempotent
});

test('window: native window (headless), view borrowed, page closes it', async () => {
  const win = new tiny.Window({ width: 400, height: 300, title: 't' });
  const view = win.view;
  assert.ok(win.handle > 0n, 'hwnd');
  assert.strictEqual(view.isClosed, false);
  assert.ok(Math.abs(view.width - 400) <= 1 && Math.abs(view.height - 300) <= 1, 'css size ' + view.width + 'x' + view.height);
  assert.ok(view.deviceScaleFactor > 0);
  const events = [];
  view.on('close', () => events.push('close'));
  win.on('closed', () => events.push('closed'));
  view.on('closed', () => events.push('view:closed'));
  view.bind('host', (m) => ({ echo: m }));
  await view.loadHTML('<title>w</title><script>window.r = host("hi").echo;</script>');
  assert.strictEqual(view.title, 'w');
  assert.strictEqual(view.eval('window.r'), 'hi');
  assert.strictEqual(view.textInputType, 0);
  view.eval('window.close()');
  await settle(50);
  assert.deepStrictEqual(events, ['close', 'view:closed', 'closed']);
  assert.strictEqual(win.isClosed, true);
  assert.throws(() => win.show(), /closed/);
});

/* ---- regressions: found while running an installer UI on the window layer ---- */

test('frame loop: a page animated by rAF alone keeps animating', async () => {
  // Deliberately no CSS animation: one re-arms the frame flag from the lifecycle
  // update, which hid that Tick() cleared needs_begin_frame_ *after* beginFrame()
  // and so dropped the next frame an rAF callback had just asked for.
  const view = new tiny.View({ width: 200, height: 100 });
  await view.loadHTML('<p id="t">tick 0</p>');
  view.eval('(function(){ var n = 0; function f(){ n++; document.getElementById("t").textContent = "tick " + n; requestAnimationFrame(f); } requestAnimationFrame(f); return 0; })()');
  await settle(600);
  const frames = view.eval('parseInt(document.getElementById("t").textContent.slice(5), 10)');
  assert.ok(frames >= 15, 'rAF frames in 600 ms: ' + frames + ' (the loop stalled)');
  view.close();
});

test('paint: right after host JS changed the page (what WM_PAINT does)', async () => {
  // The Win32 window layer paints from WM_PAINT with no tick in between. A host
  // script that changed the text left layout dirty and Blink's
  // RELEASE_ASSERT(!needsLayout) in FramePainter::paintContents took the process
  // down. _n goes straight to the addon, past the tick-if-stale guard in
  // View.paint(): if this regresses the whole run dies here without a summary.
  const view = new tiny.View({ width: 200, height: 100 });
  await view.loadHTML('<div id="t">a</div>');
  view._n.eval('(document.getElementById("t").textContent = "changed", 0)');
  const f = view._n.paint();
  assert.ok(f.data.length >= 200 * 100 * 4, 'a frame came back');
  assert.strictEqual(view.eval('document.getElementById("t").textContent'), 'changed');
  view.close();
});

test('paint: transparent view keeps alpha where the page paints nothing', async () => {
  const view = new tiny.View({ width: 200, height: 100, transparent: true });
  await view.loadHTML('<style>html,body{margin:0;background:transparent}#b{position:absolute;left:20px;top:20px;width:40px;height:40px;background:#141413;opacity:0.5}</style><div id="b"></div>');
  const f = view.paint();
  const s = view.deviceScaleFactor;
  const px = (x, y) => { const i = Math.round(y * s) * f.stride + Math.round(x * s) * 4; return [f.data[i + 2], f.data[i + 1], f.data[i], f.data[i + 3]]; };
  assert.deepStrictEqual(px(190, 90), [0, 0, 0, 0], 'the corner shows the host through');
  const half = px(40, 40);  // #141413 at 50%, premultiplied over nothing (127 or 128 after Skia's rounding)
  assert.ok(Math.abs(half[3] - 128) <= 1, 'alpha: ' + half);
  assert.ok(Math.abs(half[0] - 10) <= 1 && Math.abs(half[1] - 10) <= 1 && half[2] >= 9 && half[2] <= 10, 'premultiplied ink: ' + half);
  view.close();

  // the default stays opaque: Blink paints its white base background into the buffer
  const opaque = new tiny.View({ width: 100, height: 100 });
  await opaque.loadHTML('<style>html,body{margin:0;background:transparent}</style>x');
  assert.deepStrictEqual([...opaque.paint().data.subarray(0, 4)], [255, 255, 255, 255]);
  opaque.close();
});

test('cdp: Page.captureScreenshot keeps the colors', async () => {
  // The paint buffer is BGRA; the encoder was handed it as RGBA.
  const view = new tiny.View({ width: 200, height: 100, deviceScaleFactor: 1 });
  await view.loadHTML('<style>html,body{margin:0}#b{position:absolute;left:0;top:0;width:100px;height:100px;background:#6366f1}#c{position:absolute;left:100px;top:0;width:100px;height:100px;background:#e04040}</style><div id="b"></div><div id="c"></div>');
  view.tick();
  const { data } = await view.devtools().send('Page.captureScreenshot', { format: 'png' });
  const png = Buffer.from(data, 'base64');
  assert.deepStrictEqual(pngPixel(png, 50, 50), [99, 102, 241, 255], 'indigo #6366f1');
  assert.deepStrictEqual(pngPixel(png, 150, 50), [224, 64, 64, 255], 'red #e04040');
  view.close();
});

/* ---- window layer (v0.4): frameless / transparent windows, the user's close ---- */

test('window: transparent window shows the host through where the page paints nothing', async () => {
  // the frame the window presents, read straight from the addon: the JS
  // wrapper has no paint() for a window's view (the kernel's WM_PAINT presents it)
  const win = new tiny.Window({ width: 200, height: 100, transparent: true, deviceScaleFactor: 1 });
  await win.view.loadHTML('<style>html,body{margin:0;background:transparent}#b{position:absolute;left:20px;top:20px;width:40px;height:40px;background:#f00}</style><div id="b"></div>');
  await settle(80);
  const f = win.view._n.paint();
  const px = (x, y) => { const i = y * f.stride + x * 4; return [f.data[i + 2], f.data[i + 1], f.data[i], f.data[i + 3]]; };
  assert.deepStrictEqual(px(5, 5), [0, 0, 0, 0], 'nothing painted: fully transparent');
  assert.deepStrictEqual(px(40, 40), [255, 0, 0, 255], 'the box: opaque');
  win.close();

  // the default stays opaque: Blink's white base background
  const opaque = new tiny.Window({ width: 100, height: 60, deviceScaleFactor: 1 });
  await opaque.view.loadHTML('<style>html,body{margin:0;background:transparent}</style>x');
  await settle(80);
  assert.deepStrictEqual([...opaque.view._n.paint().data.subarray(0, 4)], [255, 255, 255, 255]);
  opaque.close();
});

test('window: window.close() from the page is not the user\'s close (onClosing is not asked)', async () => {
  // the user's X (vetoed through onClosing) is covered by the C++ suite
  // (tiny_e2e --only window_layer): nothing in a pure-JS test can send WM_CLOSE
  const win = new tiny.Window({ width: 200, height: 100, frameless: true });
  let asked = 0;
  const off = win.onClosing(() => { asked++; return false; });
  await win.view.loadHTML('<title>c</title><p>x</p>');
  win.view.eval('window.close()');
  await settle(80);
  assert.strictEqual(asked, 0, 'the page closing its own window is never vetoed');
  assert.strictEqual(win.isClosed, true, 'window gone');
  off();
  assert.strictEqual(tiny.HANDLERS.includes('closing'), true, '"closing" is a handler name');
});

test('shutdown is final: no re-init in the same process', () => {
  tiny.shutdown();
  assert.strictEqual(tiny.remoteDebuggingAddress(), null);
  assert.throws(() => tiny.init({}), /re-initialized/);
  assert.throws(() => new tiny.View({ width: 10, height: 10 }), /re-initialized/);
});

(async () => {
  let pass = 0, fail = 0;
  for (const [name, fn] of tests) {
    try {
      await fn();
      pass++;
      console.log('  ok   ' + name);
    } catch (e) {
      fail++;
      console.log('  FAIL ' + name + '\n       ' + (e && e.stack || e).toString().split('\n').join('\n       '));
    }
  }
  console.log(`${pass}/${tests.length} passed`);
  tiny.shutdown();
  process.exit(fail ? 1 : 0);
})();

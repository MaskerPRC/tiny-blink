'use strict';
/**
 * tiny-blink for Node.js: Blink + V8 (Chromium 49) as a library.
 *
 *   const tiny = require('tiny-blink');
 *   const view = new tiny.View({ width: 1024, height: 768 });
 *   await view.load('https://example.org/');
 *   fs.writeFileSync('shot.png', view.toPNG());
 *   console.log(view.eval('document.title'));
 *   tiny.shutdown();
 *
 * Model
 *   - A View is an offscreen web page. You drive it: load(), tick() (timers,
 *     network, layout), paint() (BGRA frame), eval(), mouse()/key(), bind().
 *     A 16 ms pump keeps every view ticking while the process is alive.
 *   - The DevTools protocol (CDP) is a first-class citizen: view.devtools()
 *     gives a promise based send(); remote debugging (chrome://inspect,
 *     puppeteer) is one option away: tiny.init({ remoteDebuggingPort: 0 }).
 *   - Window is a native Win32 window hosting a View (the kernel's window
 *     layer paints it; you never call paint() on it).
 *
 * Threading: the kernel is single-threaded (M49 Blink). Every call must
 * happen on the thread that first used it (the main thread, or the worker
 * that called tiny.init()); from elsewhere you get TINY_ERR_WRONG_THREAD.
 */

const fs = require('fs');
const path = require('path');
const { EventEmitter } = require('events');
const png = require('./lib/png');

const ROOT = __dirname;

/* The addon imports the kernel dll (tiny_full.dll, or tiny_nano.dll when the
 * addon was built with `-- -Dkernel=tiny_nano`, see README). The Windows
 * loader looks in node.exe's directory, the system dirs and PATH - never in
 * the package - so tiny/ goes to the front of PATH before the addon is
 * loaded. icudtl.dat and the V8 blobs live next to the dll, which is where
 * the kernel looks first. */
function loadAddon() {
  const key = Object.keys(process.env).find((k) => k.toUpperCase() === 'PATH') || 'PATH';
  const tinyDir = path.join(ROOT, 'tiny');
  process.env[key] = tinyDir + path.delimiter + (process.env[key] || '');
  if (!process.env.TINY_DEVTOOLS_FE && fs.existsSync(path.join(ROOT, 'devtools_fe'))) {
    process.env.TINY_DEVTOOLS_FE = path.join(ROOT, 'devtools_fe');
  }
  const names = ['build/Release/tiny_blink.node', 'build/Debug/tiny_blink.node', 'tiny_blink.node'];
  for (const n of names) {
    const file = path.join(ROOT, n);
    if (fs.existsSync(file)) return file;
  }
  throw new Error(
    'tiny_blink.node not built: run "npx node-gyp rebuild" in ' + ROOT +
    ' (needs the Node.js headers and Visual Studio; see README.md)');
}

const addon = require(loadAddon());

/* ------------------------------------------------------------------ state */

const HANDLERS = addon.handlers.split(/\s+/);
const HANDLER_SET = new Set(HANDLERS);
const LOG_LEVELS = { debug: 0, info: 1, warn: 2, error: 3 };

const state = {
  initialized: false,
  ended: false,       /* shutdown() ran: M49 Blink cannot come up twice in a process */
  views: new Set(),
  windows: new Set(),
  pump: null,
  pumpIntervalMs: 16,
};

function init(opts = {}) {
  if (!state.initialized) {
    if (state.ended) {
      throw new Error('tiny-blink: shutdown() was already called; the kernel cannot be re-initialized in the same process (M49 Blink) - start a new process');
    }
    const cfg = {};
    for (const k of ['dataDir', 'locale', 'acceptLanguages', 'userAgent', 'proxy', 'headless', 'deviceScaleFactor', 'remoteDebuggingPort', 'log']) {
      if (opts[k] !== undefined) cfg[k] = opts[k];
    }
    if (cfg.remoteDebuggingPort === 0) cfg.remoteDebuggingPort = -1;  // JS: 0 = pick a free port (the kernel's 0 = off)
    addon.init(cfg);
    state.initialized = true;
    process.on('exit', () => {
      try {
        shutdown();
      } catch (e) {
        /* the kernel is gone anyway */
      }
    });
  }
  return module.exports;
}

function shutdown() {
  if (!state.initialized) return module.exports;
  for (const w of [...state.windows]) w.close();
  for (const v of [...state.views]) v.close();
  stopPump();
  addon.shutdown();
  state.initialized = false;
  state.ended = true;
  return module.exports;
}

/* the pump: tick every view (page timers, network, CDP) and dispatch the
 * native windows' messages. Keeps the process alive while a view exists. */
function startPump() {
  if (state.pump) return;
  state.pump = setInterval(() => {
    try {
      if (state.windows.size) addon.pump();
      for (const v of state.views) {
        if (!v.isClosed) v.tick();
      }
    } catch (e) {
      process.emitWarning('tiny-blink pump: ' + (e && e.stack || e));
    }
  }, state.pumpIntervalMs);
}

function stopPump() {
  if (state.pump) clearInterval(state.pump);
  state.pump = null;
}

function setPumpInterval(ms) {
  state.pumpIntervalMs = Math.max(1, ms | 0);
  if (state.pump) {
    stopPump();
    startPump();
  }
}

/* -------------------------------------------------------------- utilities */

const MOD = { SHIFT: 1, CTRL: 2, ALT: 4, META: 8, KEYPAD: 16, AUTOREPEAT: 32, LEFT_BTN: 64, MIDDLE_BTN: 128, RIGHT_BTN: 256, CAPSLOCK: 512, NUMLOCK: 1024 };
const MOUSE = { DOWN: 0, UP: 1, MOVE: 2 };
const BUTTON = { NONE: -1, LEFT: 0, MIDDLE: 1, RIGHT: 2 };
const KEY = { DOWN: 0, UP: 1 };
const LOAD = { IDLE: 0, LOADING: 1, DONE: 2 };

/* Win32 virtual-key codes (what View.key / View.press take) */
const VK = {
  BACK: 0x08, TAB: 0x09, ENTER: 0x0d, SHIFT: 0x10, CTRL: 0x11, ALT: 0x12, PAUSE: 0x13,
  CAPSLOCK: 0x14, ESCAPE: 0x1b, SPACE: 0x20, PAGEUP: 0x21, PAGEDOWN: 0x22, END: 0x23,
  HOME: 0x24, LEFT: 0x25, UP: 0x26, RIGHT: 0x27, DOWN: 0x28, PRINTSCREEN: 0x2c, INSERT: 0x2d,
  DELETE: 0x2e, '0': 0x30, '1': 0x31, '2': 0x32, '3': 0x33, '4': 0x34, '5': 0x35, '6': 0x36,
  '7': 0x37, '8': 0x38, '9': 0x39, A: 0x41, B: 0x42, C: 0x43, D: 0x44, E: 0x45, F: 0x46, G: 0x47,
  H: 0x48, I: 0x49, J: 0x4a, K: 0x4b, L: 0x4c, M: 0x4d, N: 0x4e, O: 0x4f, P: 0x50, Q: 0x51, R: 0x52,
  S: 0x53, T: 0x54, U: 0x55, V: 0x56, W: 0x57, X: 0x58, Y: 0x59, Z: 0x5a, LWIN: 0x5b, RWIN: 0x5c,
  NUMPAD0: 0x60, NUMPAD1: 0x61, NUMPAD2: 0x62, NUMPAD3: 0x63, NUMPAD4: 0x64, NUMPAD5: 0x65,
  NUMPAD6: 0x66, NUMPAD7: 0x67, NUMPAD8: 0x68, NUMPAD9: 0x69, MULTIPLY: 0x6a, ADD: 0x6b,
  SUBTRACT: 0x6d, DECIMAL: 0x6e, DIVIDE: 0x6f, F1: 0x70, F2: 0x71, F3: 0x72, F4: 0x73, F5: 0x74,
  F6: 0x75, F7: 0x76, F8: 0x77, F9: 0x78, F10: 0x79, F11: 0x7a, F12: 0x7b,
};

function modsMask(mods) {
  if (!mods) return 0;
  if (typeof mods === 'number') return mods;
  let m = 0;
  for (const k of [].concat(mods)) m |= MOD[String(k).toUpperCase()] || 0;
  return m;
}

function buttonId(button) {
  if (button === undefined || button === null) return BUTTON.LEFT;
  if (typeof button === 'number') return button;
  return BUTTON[String(button).toUpperCase()] !== undefined ? BUTTON[String(button).toUpperCase()] : BUTTON.LEFT;
}

function vkCode(key) {
  if (typeof key === 'number') return key;
  const k = String(key);
  if (k.length === 1) {
    const up = k.toUpperCase();
    return VK[up] !== undefined ? VK[up] : k.charCodeAt(0);
  }
  return VK[k.toUpperCase()] !== undefined ? VK[k.toUpperCase()] : parseInt(k, 10);
}

function sleep(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

/* ---------------------------------------------------------------- CDP session */

/**
 * One raw CDP session on a view (what the DevTools front-end and puppeteer
 * speak). Responses resolve the promise of the matching send(); protocol
 * events are emitted by method name with the params object.
 *
 *   const cdp = view.devtools();
 *   await cdp.send('DOM.enable');
 *   const { result } = await cdp.send('Page.captureScreenshot', { format: 'png' });
 *   cdp.on('Console.messageAdded', (p) => console.log(p.message.text));
 */
class DevToolsSession extends EventEmitter {
  constructor(view) {
    super();
    this._view = view;
    this._nextId = 0;
    this._pending = new Map();
    this.attached = false;
    // M49 speaks the pre-V8-inspector protocol: console messages are
    // Console.messageAdded once Console is enabled. Emit today's
    // Runtime.consoleAPICalled as well so modern client code works as is.
    this.on('Console.messageAdded', (p) => {
      const m = (p && p.message) || {};
      const byLevel = { log: 'log', info: 'info', warning: 'warning', error: 'error', debug: 'debug' };
      const type = m.type && m.type !== 'log' && m.type !== 'dir' ? m.type : (byLevel[m.level] || 'log');
      this.emit('Runtime.consoleAPICalled', {
        type, args: m.parameters || [], executionContextId: 0,
        timestamp: m.timestamp || 0, stackTrace: m.stackTrace, text: m.text,
      });
    });
    view.on('cdp', (json) => this._onMessage(json));
  }

  attach() {
    if (!this.attached) {
      this._view._n.devtoolsAttach();
      this.attached = true;
    }
    return this;
  }

  /** send(method, params?) -> Promise<result object>; rejects on a CDP error */
  send(method, params = {}) {
    this.attach();
    const id = ++this._nextId;
    return new Promise((resolve, reject) => {
      this._pending.set(id, { resolve, reject, method });
      this._view._n.devtoolsSend(JSON.stringify({ id, method, params }));
      if (method === 'Runtime.enable') this._raw('Console.enable');  // see the constructor
    });
  }

  _raw(method, params = {}) {
    this._view._n.devtoolsSend(JSON.stringify({ id: ++this._nextId, method, params }));
  }

  detach() {
    if (!this.attached) return;
    this.attached = false;
    this._view._n.devtoolsDetach();
    for (const p of this._pending.values()) p.reject(new Error('devtools session detached'));
    this._pending.clear();
  }

  _onMessage(json) {
    let msg;
    try {
      msg = JSON.parse(json);
    } catch (e) {
      return;
    }
    if (msg.id !== undefined) {
      const p = this._pending.get(msg.id);
      if (!p) return;
      this._pending.delete(msg.id);
      if (msg.error) {
        const err = new Error(msg.error.message || ('CDP error ' + msg.error.code));
        err.code = msg.error.code;
        err.data = msg.error.data;
        err.method = p.method;
        p.reject(err);
      } else {
        p.resolve(msg.result === undefined ? {} : msg.result);
      }
      return;
    }
    this.emit(msg.method, msg.params);
    this.emit('*', msg.method, msg.params);
  }
}

/* --------------------------------------------------------------------- View */

/**
 * An offscreen web page.
 * @param {{width?: number, height?: number, deviceScaleFactor?: number,
 *          transparent?: boolean}} [options]  width/height are CSS pixels
 */
class View extends EventEmitter {
  constructor(options = {}) {
    super();
    init();
    const width = Math.max(1, options.width | 0 || 800);
    const height = Math.max(1, options.height | 0 || 600);
    this._transparent = !!options.transparent;
    this._borrowed = false;
    this._registered = new Set();
    this._loadWaiters = [];
    this._cdp = null;
    this._url = '';
    this._title = '';
    this._loadingState = 0;
    this._progress = 0;
    this._closed = false;
    this._stale = false;  // page changed since the last tick (see paint)
    if (options && options._native) {
      this._n = options._native;        // a Window's view: the window owns it
      this._borrowed = true;
    } else {
      const cfg = { width, height, transparent: this._transparent };
      if (options.deviceScaleFactor) cfg.deviceScaleFactor = Number(options.deviceScaleFactor);
      this._n = new addon.View(cfg);
      // CSS px -> device px with the scale the kernel settled on
      const dw = Math.round(width * this._n.deviceScaleFactor());
      const dh = Math.round(height * this._n.deviceScaleFactor());
      if (dw !== width || dh !== height) this._n.resize(dw, dh);
    }
    this._watch();
    state.views.add(this);
    startPump();
  }

  _watch() {
    this.on('url', (u) => { this._url = u; });
    this.on('title', (t) => { this._title = t; });
    this.on('loading', (s, p) => {
      this._loadingState = s;
      this._progress = p;
      if (s === LOAD.DONE) {
        const waiters = this._loadWaiters;
        this._loadWaiters = [];
        for (const w of waiters) w.resolve(this);
      }
    });
    this.on('loadError', (url, desc, code, provisional) => {
      if (!provisional) return;
      const waiters = this._loadWaiters;
      this._loadWaiters = [];
      for (const w of waiters) {
        const err = new Error('failed to load ' + url + ': ' + desc + ' (' + code + ')');
        err.code = code;
        err.url = url;
        w.reject(err);
      }
    });
    this.on('close', () => this._markClosed());
  }

  _register(name) {
    if (this._registered.has(name) || typeof name !== 'string' || !HANDLER_SET.has(name)) return;
    this._registered.add(name);
    this._n.setHandler(name, name === 'closing' ? () => closingAllowed(this) : (...args) => this.emit(name, ...args));
  }

  on(name, fn) { this._register(name); return super.on(name, fn); }
  addListener(name, fn) { this._register(name); return super.addListener(name, fn); }
  once(name, fn) { this._register(name); return super.once(name, fn); }
  prependListener(name, fn) { this._register(name); return super.prependListener(name, fn); }
  prependOnceListener(name, fn) { this._register(name); return super.prependOnceListener(name, fn); }

  /* ---- lifecycle ---- */

  /** load a URL (or data:/file: URL); resolves when the main frame is done */
  load(url) {
    this._needAlive();
    const promise = this._waitLoad();
    this._n.loadURL(String(url));
    return promise;
  }

  /** load an HTML string; baseUrl (optional) resolves relative URLs */
  loadHTML(html, baseUrl) {
    this._needAlive();
    const promise = this._waitLoad();
    this._n.loadHTML(String(html), baseUrl ? String(baseUrl) : undefined);
    return promise;
  }

  _waitLoad() {
    this._loadWaiters = [];  // a new load supersedes whoever was waiting
    return new Promise((resolve, reject) => {
      this._loadWaiters.push({ resolve, reject });
    });
  }

  stop() { this._needAlive(); this._n.stop(); return this; }
  reload() {
    this._needAlive();
    const promise = this._waitLoad();
    this._n.reload();
    return promise;
  }

  /** resize in CSS pixels */
  resize(width, height) {
    this._needAlive();
    if (this._borrowed) throw new Error('the window owns this view: use window.move()');
    const s = this._n.deviceScaleFactor();
    this._n.resize(Math.max(1, Math.round(width * s)), Math.max(1, Math.round(height * s)));
    return this;
  }

  /** run the page's timers / network / layout once; returns the tick report */
  tick() {
    if (this._closed) return { needsPaint: false, loadingState: this._loadingState, progress: this._progress };
    this._stale = false;
    let r;
    try {
      r = this._n.tick();
    } catch (e) {
      // the page / the user closed the view during the call: the 'close'
      // event has been delivered, the teardown follows on setImmediate
      if (this._closed || /closed/.test(e.message)) return { needsPaint: false, loadingState: this._loadingState, progress: this._progress };
      throw e;
    }
    this._loadingState = r.loadingState;
    this._progress = r.progress;
    return r;
  }

  /**
   * Paint the page. Returns { data: Buffer(BGRA), width, height, stride,
   * dirty: [x, y, w, h] } in device pixels. The Buffer is the SAME object on
   * every call (no allocation per frame): copy it if you keep it around.
   * Style/layout run in tick(); when input or eval() changed the page since
   * the last tick, one is run first so the frame is never a step behind.
   */
  paint() {
    this._needAlive();
    if (this._stale) this.tick();
    return this._n.paint();
  }

  /** convenience: PNG bytes of the current frame */
  toPNG() {
    return png.encode(this.paint(), { opaque: !this._transparent });
  }

  close() {
    if (this._closed) return this;
    this._closed = true;
    if (this._cdp) this._cdp.detach();
    for (const w of this._loadWaiters) w.reject(new Error('view closed'));
    this._loadWaiters = [];
    if (!this._borrowed) this._n.close();
    state.views.delete(this);
    this.emit('closed');
    if (!state.views.size && !state.windows.size) stopPump();
    return this;
  }

  _markClosed() {
    // window.close() from the page: let every 'close' listener see it first,
    // then tear down outside the kernel call that delivered the event
    setImmediate(() => {
      if (!this._closed) this.close();
    });
  }

  _needAlive() {
    if (this._closed) throw new Error('the view is closed');
  }

  /* ---- script ---- */

  /**
   * Evaluate JavaScript in the page and get the result back as a JS value
   * (JSON round trip: undefined, functions and DOM nodes come back as null /
   * undefined, Dates as strings). The source runs through eval() in the page:
   * use `window.x = ...` rather than `var x = ...` for globals. Throws an
   * Error carrying the page's exception message when the script throws.
   */
  eval(source) {
    this._needAlive();
    // the kernel returns ToString(result); we make the page do the JSON
    // (v8 4.9 has no host-side JSON) and catch the exception while at it
    const wrapped =
      '(function(){ try { return JSON.stringify({ ok: true, value: eval(' + JSON.stringify(String(source)) +
      ') }); } catch (e) { return JSON.stringify({ ok: false, error: String((e && e.message) || e), name: e && e.name, stack: e && e.stack }); } })()';
    const raw = this._n.eval(wrapped);
    let r;
    try {
      r = JSON.parse(raw);
    } catch (e) {
      return raw;
    }
    if (!r || typeof r !== 'object') return raw;
    if (r.ok === false) {
      const err = new Error(r.error || 'script error');
      if (r.name) err.name = r.name;
      if (r.stack) err.pageStack = r.stack;
      throw err;
    }
    return r.value;
  }

  /**
   * Poll an expression every `interval` ms until it is truthy (the pump keeps
   * the page running in between); resolves with the value. For an async
   * result, have the page store it (fetch(...).then(r => window.r = r)) and
   * poll for the slot: view.waitFor('window.r').
   */
  async waitFor(expression, { timeout = 15000, interval = 16 } = {}) {
    const src = typeof expression === 'function' ? '(' + expression.toString() + ')()' : expression;
    const deadline = Date.now() + timeout;
    for (;;) {
      let v;
      try {
        v = this.eval(src);
      } catch (e) {
        v = undefined;
      }
      if (v) return v;
      if (Date.now() > deadline) throw new Error('waitFor timed out: ' + src);
      await sleep(interval);
    }
  }

  /** window[name](...args) callable from the page; must return synchronously
   *  a JSON-serializable value (or undefined). Runs while the page is
   *  executing: do not touch the view from inside. */
  bind(name, fn) {
    this._needAlive();
    this._n.bind(String(name), (...args) => fn(...args));
    return this;
  }

  executeCommand(command) { this._needAlive(); this._n.executeCommand(command); return this; }

  /* ---- input (CSS pixels; the view scales) ---- */

  mouse(type, x, y, { button, mods } = {}) {
    this._needAlive();
    const s = this._n.deviceScaleFactor();
    const t = typeof type === 'string' ? MOUSE[type.toUpperCase()] : type;
    this._n.mouse(t, Math.round(x * s), Math.round(y * s), buttonId(button), modsMask(mods));
    return this;
  }
  moveMouse(x, y, opts) { return this.mouse('move', x, y, { button: 'none', ...opts }); }
  mouseDown(x, y, opts) { return this.mouse('down', x, y, opts); }
  mouseUp(x, y, opts) { return this.mouse('up', x, y, opts); }
  click(x, y, opts = {}) {
    this.mouse('down', x, y, opts);
    this.mouse('up', x, y, opts);
    return this;
  }
  mouseLeave() { this._needAlive(); this._n.mouseLeave(); return this; }
  /** wheel by ticks (notches); the kernel applies the system lines-per-notch */
  wheel(dxTicks, dyTicks, x = 0, y = 0, { mods } = {}) {
    this._needAlive();
    const s = this._n.deviceScaleFactor();
    this._n.wheel(dxTicks, dyTicks, Math.round(x * s), Math.round(y * s), modsMask(mods));
    return this;
  }
  focus(on = true) { this._needAlive(); this._n.focus(!!on); return this; }

  /** raw key event: key is a VK name ('ENTER', 'A', 'F5', ...) or code */
  key(type, key, { mods } = {}) {
    this._needAlive();
    const t = typeof type === 'string' ? KEY[type.toUpperCase()] : type;
    const vk = vkCode(key);
    const down = t === KEY.DOWN;
    // lparam: repeat 1, scan code 0 (the kernel maps it), extended flag for
    // the arrow / nav keys and the keypad enter
    const extended = [0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2d, 0x2e, 0x5b, 0x5c, 0x5d, 0x5f, 0x90].includes(vk) || (vk === 0x0d && (modsMask(mods) & MOD.NUMPAD));
    const lparam = 1 | (extended ? 1 << 24 : 0) | (down ? 0 : (1 << 30) | (1 << 31));
    this._n.keyRaw(t, vk, lparam >>> 0, modsMask(mods));
    return this;
  }
  keyDown(key, opts) { return this.key('down', key, opts); }
  keyUp(key, opts) { return this.key('up', key, opts); }
  press(key, opts = {}) {
    this.key('down', key, opts);
    this.key('up', key, opts);
    return this;
  }
  /** type text into the focused editable: one Char event per UTF-16 unit
   *  (BMP characters, so keypress/input fire per character like real typing);
   *  characters outside the BMP go in through the IME commit path */
  typeText(text) {
    this._needAlive();
    for (const ch of String(text)) {
      const cp = ch.codePointAt(0);
      if (cp > 0xffff) this._n.imeCommit(ch);
      else this._n.char(cp, 0);
    }
    return this;
  }
  /** legacy: key with a character (RawKeyDown + Char) */
  keyChar(type, key, ch, { mods } = {}) {
    this._needAlive();
    const t = typeof type === 'string' ? KEY[type.toUpperCase()] : type;
    this._n.key(t, vkCode(key), typeof ch === 'string' ? ch.charCodeAt(0) : (ch | 0), modsMask(mods));
    return this;
  }

  /* ---- IME ---- */
  imeSetComposition(text, caretIndex) { this._needAlive(); this._n.imeSetComposition(text, caretIndex === undefined ? Array.from(String(text)).length * 2 : caretIndex); return this; }
  imeCommit(text) { this._needAlive(); this._n.imeCommit(text); return this; }
  imeCancel() { this._needAlive(); this._n.imeCancel(); return this; }
  get imeComposing() { return !!this._n.imeIsComposing(); }
  get textInputType() { return this._n.textInputType(); }

  /** run a menu item the host picked from a 'contextMenu' event (item.action) */
  contextMenuAction(action) { this._needAlive(); this._n.contextMenuAction(action | 0); return this; }

  /* ---- DevTools ---- */

  /** the view's CDP session (created on first use) */
  devtools() {
    this._needAlive();
    if (!this._cdp) this._cdp = new DevToolsSession(this);
    return this._cdp;
  }

  /** DevTools front-end in its own native window (needs devtools_fe/) */
  openDevTools() {
    this._needAlive();
    this._n.openDevTools();
    return this;
  }

  remoteDebuggingUrl() { return this._n.remoteDebuggingUrl(); }

  /* ---- getters ---- */

  get url() { return this._url; }
  get title() { return this._title; }
  get loadingState() { return this._loadingState; }
  get progress() { return this._progress; }
  get isLoading() { return this._loadingState === LOAD.LOADING; }
  get deviceScaleFactor() { return this._n.deviceScaleFactor(); }
  get isClosed() { return this._closed; }
  /** CSS pixel size */
  get width() { return Math.round(this._n.size().width / this.deviceScaleFactor); }
  get height() { return Math.round(this._n.size().height / this.deviceScaleFactor); }
  get tooltip() { const t = this._n.tooltip(); return t === undefined ? null : t; }
}

/* ------------------------------------------------------------------- Window */

// input and script calls change the page: the next paint() runs a tick first
// (style recalc and layout happen there, not in paint)
for (const m of ['eval', 'mouse', 'mouseLeave', 'wheel', 'focus', 'key', 'typeText', 'keyChar',
  'imeSetComposition', 'imeCommit', 'imeCancel', 'executeCommand', 'contextMenuAction', 'resize', 'stop', 'reload']) {
  const original = View.prototype[m];
  View.prototype[m] = function (...args) {
    const result = original.apply(this, args);
    this._stale = true;
    return result;
  };
}

/**
 * 'closing' is a question, not a notification: every listener runs and a
 * single `false` keeps the window open. (The kernel needs the answer before
 * the callback returns, so this cannot go through EventEmitter's emit.)
 */
function closingAllowed(view) {
  let allowed = true;
  for (const listener of view.listeners('closing')) {
    try {
      if (listener() === false) allowed = false;
    } catch (e) {
      process.emitWarning("tiny-blink: a 'closing' listener threw: " + ((e && e.stack) || e));
    }
  }
  return allowed;
}

/**
 * A native Win32 window showing a View. Call show(), then let the pump run;
 * the page is live until the user closes the window or you call close().
 *
 *   const win = new tiny.Window({ width: 1000, height: 560, title: 'hello' });
 *   win.show();
 *   await win.view.load('file:///D:/app/index.html');
 *
 * Options: x, y, width, height (CSS pixels unless sizeIsLogical is false),
 * title, deviceScaleFactor, parentHwnd, and the two looks:
 *   frameless:   no caption or border; still a taskbar button, Alt+F4 and
 *                minimize. Without x/y it is centred on the primary monitor.
 *   transparent: per-pixel alpha: what the page leaves unpainted shows the
 *                desktop through (a page can draw its own rounded corners).
 *                Implies frameless. Nothing is on screen until the first frame.
 */
class Window extends EventEmitter {
  constructor(options = {}) {
    super();
    init();
    const cfg = {
      width: options.width | 0 || 800,
      height: options.height | 0 || 600,
      title: options.title || 'tiny-blink',
      sizeIsLogical: options.sizeIsLogical !== false,
    };
    if (options.x) cfg.x = options.x;
    if (options.y) cfg.y = options.y;
    if (options.deviceScaleFactor) cfg.deviceScaleFactor = Number(options.deviceScaleFactor);
    if (options.parentHwnd !== undefined) cfg.parentHwnd = options.parentHwnd;
    if (options.frameless) cfg.frameless = true;
    if (options.transparent) cfg.transparent = true;
    this._n = new addon.Window(cfg);
    this.view = new View({ _native: this._n.view() });
    this._closed = false;
    // page window.close() or the user's X: both end the window, after the
    // view's own 'closed' listeners have run
    this.view.on('closed', () => setImmediate(() => this.close()));
    // the user's X is a question first: see onClosing()
    this._closing = new Set();
    this.view.on('closing', () => {
      let allowed = true;
      for (const listener of this._closing) if (listener() === false) allowed = false;
      return allowed;
    });
    state.windows.add(this);
    startPump();
  }

  /**
   * The USER tried to close the window (title bar X, Alt+F4, the taskbar).
   * Return false from the listener to keep it open - typically to confirm
   * first and close() later. close() itself is never asked, nor is a
   * window.close() from the page. Returns an unsubscribe function.
   */
  onClosing(listener) {
    this._closing.add(listener);
    return () => this._closing.delete(listener);
  }

  show(on = true) { this._needAlive(); this._n.show(!!on); return this; }
  hide() { return this.show(false); }
  /** move / resize: CSS pixels (sizeIsLogical) */
  move(x, y, width, height) {
    this._needAlive();
    const s = this.view.deviceScaleFactor;
    this._n.move(x, y, Math.round(width * s), Math.round(height * s));
    return this;
  }
  setTitle(title) { this._needAlive(); this._n.setTitle(String(title)); return this; }
  /** the HWND as a BigInt (use with SetParent & friends) */
  get handle() { return this._n.handle(); }
  get isClosed() { return this._closed; }

  close() {
    if (this._closed) return this;
    this._closed = true;
    state.windows.delete(this);
    if (this.view && !this.view.isClosed) this.view.close();
    this._n.close();
    this.emit('closed');
    if (!state.views.size && !state.windows.size) stopPump();
    return this;
  }

  _needAlive() {
    if (this._closed) throw new Error('the window is closed');
  }
}

/* --------------------------------------------------------------- exports */

const tiny = {
  version: addon.version(),
  addon,
  View,
  Window,
  DevToolsSession,
  png,
  init,
  shutdown,
  setPumpInterval,
  remoteDebuggingAddress: () => {
    const a = addon.remoteDebuggingAddress();
    return a === null || a === undefined || a === '' ? null : a;
  },
  stat: (id) => addon.stat(id),
  MOUSE,
  BUTTON,
  MOD,
  KEY,
  VK,
  LOAD,
  HANDLERS,
};

module.exports = tiny;

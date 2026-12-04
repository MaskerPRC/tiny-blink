# tiny-blink for Node.js

Blink + V8(Chromium 49)做成的 HTML GUI 内核,通过 N-API 给 Node.js 用:离屏渲染、
CDP DevTools、原生窗口。对标 miniblink,但可复现、DevTools 是一等公民。

```
node.exe
 └─ tiny_blink.node          N-API 插件(本目录 src/addon.cc,node-gyp 编译,约 200 KB)
     └─ tiny_full.dll        内核(Blink 49 + V8 4.9 + Skia,30 MB,静态 CRT,只依赖系统 DLL)
         ├─ icudtl.dat       裁剪过的 ICU 数据(web 预设 6.9 MB / gui 预设 1.8 MB)
         ├─ natives_blob.bin / snapshot_blob.bin   V8 启动数据
         └─ devtools_fe/     DevTools 前端(可选,4.6 MB;只有 openDevTools() 需要)
```

精简内核 **nanoblink**(`tiny_nano.dll`,砍掉 WebGL/WebAudio/IndexedDB/WebSQL/ServiceWorker 等 43 个
功能域,页面里对应对象为 undefined;渲染/CSS/SVG/canvas2d/storage/fetch/WebSocket/crypto/workers/
CDP/DevTools 不变,见仓库 docs/00 M10)同一个 C ABI,插件只换链接名:

```bat
py -3 tools\package.py nodejs\tiny-blink --variant nano --nodejs
cd nodejs\tiny-blink && npx node-gyp rebuild -- -Dkernel=tiny_nano
```

## 构建

需要 Node ≥ 16.11(x64)和 Visual Studio 2019/2022(含 C++ 工具集和 Windows SDK)。
内核 DLL 是 VS2015 编好的二进制,插件是 C ABI,所以用哪个版本的 VS 编插件都行。

```bat
cd nodejs\tiny-blink
:: 内核文件由仓库根目录的 tools/package.py --nodejs 生成(已经生成过就不用再跑)
::   py -3 tools\package.py nodejs\tiny-blink --preset web --nodejs
npx node-gyp rebuild          :: 或 npm install(npm 自带的 node-gyp 会自动跑)
```

`npx node-gyp` 首次会从 nodejs.org 下载当前 Node 版本的头文件;
也可以 `node-gyp rebuild --nodedir=<带 include/node 的源码目录>`。

## 三个例子

```js
const tiny = require('tiny-blink');

// 1. 截图:加载、等待、拍一张
const view = new tiny.View({ width: 1024, height: 768 });
await view.load('https://example.org/');
fs.writeFileSync('shot.png', view.toPNG());          // 零依赖 PNG 编码

// 2. 取数:等页面把数据吐出来,直接从 DOM 拿结构化的东西
await view.waitFor('document.querySelectorAll("#list li").length >= 4');
const items = view.eval('Array.from(document.querySelectorAll("#list li"), li => li.textContent)');

// 3. 原生窗口:内核负责绘制、输入、IME;页面可以直接调 Node 函数
const win = new tiny.Window({ width: 900, height: 560, title: '我的应用' });
win.view.bind('readFile', (p) => ({ ok: true, text: fs.readFileSync(p, 'utf8') }));
await win.view.load('file:///D:/app/index.html');
win.show();

// 4. DevTools 协议(puppeteer 说的那套)
const cdp = view.devtools();
const { result } = await cdp.send('Runtime.evaluate', { expression: 'document.title', returnByValue: true });
const { data } = await cdp.send('Page.captureScreenshot', { format: 'png' });
```

完整可运行的在 `examples/`:

| 例子 | 做什么 |
|---|---|
| `node examples/screenshot.js [url] [out.png]` | 加载页面、绑定函数给页面调、点按钮、写 PNG |
| `node examples/dom-scrape.js [url]` | 等待异步渲染、滚动触发懒加载、结构化提取 |
| `node examples/devtools.js [url]` | CDP 会话:事件、按 nodeId 走 DOM、设备模拟截图、断点、远程调试地址 |
| `node examples/window.js [url]` | 原生 Win32 窗口 + 页面同步调用 Node |

测试:`node test/run.js`(不依赖网络)。

## 模型

**View** 是一张离屏网页。你不 tick 它就不动:16 ms 一个的 pump 让所有活着的 View 跑定时器、
网络、布局;`paint()` 把当前帧交给你(BGRA Buffer,零拷贝,每帧复用同一块),`eval()` 取数据,
`mouse()/key()/typeText()` 喂输入,`bind()` 把 Node 函数暴露给页面。
**所有坐标都是 CSS 像素**,包装层按 `deviceScaleFactor`(默认跟随系统 DPI)换算成设备像素。

**CDP** 是和 DevTools 前端、puppeteer 同一套协议:`view.devtools().send(method, params)` 返回
Promise,协议事件按方法名 emit(`cdp.on('Network.responseReceived', ...)`)。
`tiny.init({ remoteDebuggingPort: 0 })` 再打开一个端口,chrome://inspect、puppeteer 都能接。
M49 的协议比今天的 Chrome 老:控制台消息是 `Console.messageAdded`(`Runtime.enable` 时顺带打开),
`Runtime.exceptionThrown`、`Target.*`、`/json/new` 这些没有;`devtools()` 会把
`Console.messageAdded` 同时再 emit 成 `Runtime.consoleAPICalled`,按新协议写的代码照样能跑。

**Window** 是原生 Win32 窗口,内核的窗口层负责绘制、消息循环(由 pump 驱动)、输入、IME、
右键菜单、tooltip。`window.view` 就是一个 View(只是 `paint()/resize()` 不归你管)。

### 线程
内核是单线程的(M49 Blink):所有调用必须在第一次使用它的线程上(主线程,或者某个
worker 里 `tiny.init()` 之后都在那个 worker 用);从别的线程调用得到 `TINY_ERR_WRONG_THREAD`。
一个进程一个内核。

### 生命周期
- `View.close()` 释放一张页面;不 close 的 View 会被 pump 一直 tick(进程因此不会退出)。
  做完事 `view.close()` 或 `tiny.shutdown()`。
- `process.on('exit')` 自动 `shutdown()`(关窗口、销毁 View、内核下线)。
- `shutdown()` 是终点:M49 Blink 在一个进程里只能起来一次,之后再 `init()` / `new View()`
  会抛错(内核也返回 `TINY_ERR_UNSUPPORTED`)。要重来就开新进程。
- 页面 `window.close()` 触发 `'close'` 事件;窗口被用户关掉时 View 收到 `'close'`,Window 收到 `'closed'`。

## API

### 模块
| | |
|---|---|
| `tiny.init({ dataDir, locale, acceptLanguages, userAgent, proxy, deviceScaleFactor, remoteDebuggingPort, headless, log })` | 建第一个 View 之前调一次;不调就用默认值。`dataDir` 给 cookies + localStorage 持久化(不给 = 内存)。`remoteDebuggingPort: 0` = 随机端口。`log: true \| 'info' \| 'debug'` 把内核日志打到 stderr |
| `tiny.shutdown()` | 关掉一切;之后可以再 `init()` |
| `tiny.version` / `tiny.remoteDebuggingAddress()` / `tiny.stat(id)` / `tiny.setPumpInterval(ms)` | |
| `tiny.png.encode(frame, { opaque })` | `view.toPNG()` 用的编码器 |
| `tiny.MOUSE / BUTTON / MOD / KEY / VK / LOAD` | 输入常量 |

### View 事件(EventEmitter)
`console(level, text, source, line)`、`loading(state, progress)`、`title(text)`、`url(text)`、
`loadError(url, description, code, isProvisional)`、`tooltip(text|null)`、`cursor(id)`、
`imeCaret(x, y, height)`、`contextMenu({ x, y, selectedText, linkUrl, imageUrl, editable, items })`
(有监听者 = 你接管菜单,`view.contextMenuAction(item.action)` 执行某一项)、
`alert / confirm / prompt / fileChooser(...)`(通知用:Node 里没有原生对话框,内核已自动按
"确定 / 取消 / 空输入 / 不选文件"回答)、`createView(width, height)`(window.open 被拒绝的通知)、
`close`(页面要关自己)、`closed`(View 已销毁)、`cdp(json)`(CDP 原始报文,`devtools()` 用)。

### View 方法
| | |
|---|---|
| `load(url)` / `loadHTML(html, baseUrl?)` / `reload()` → Promise | 主框架加载完 resolve;`loadError`(provisional)reject |
| `stop()`, `resize(w, h)`, `tick()` → `{ needsPaint, loadingState, progress }` | |
| `paint()` → `{ data: Buffer(BGRA), width, height, stride, dirty }` | 设备像素;`data` 每次是同一个 Buffer,要留就 `Buffer.from(frame.data)` |
| `toPNG()` → Buffer | |
| `eval(source)` → 值 | 结果经 JSON 往返(undefined / 函数 / DOM 节点 → null;Date → 字符串)。脚本抛错时这里抛 `Error`(带页面里的 message) |
| `waitFor(expr, { timeout, interval })` → Promise<值> | 轮询到真值;超时抛错 |
| `bind(name, fn)` | 页面里 `window.name(...args)` 同步调用 `fn`;参数和返回值经 JSON(对象、数组都行)。`fn` 里不要再碰这个 View(页面正等着) |
| `mouse(type, x, y, { button, mods })`, `click`, `moveMouse`, `mouseDown/Up`, `mouseLeave`, `wheel(dx, dy, x, y)`, `focus(on)` | CSS 像素 |
| `key(type, 'ENTER' \| 'A' \| 0x0d, { mods })`, `press(key)`, `typeText(text)`, `keyChar(...)` | `VK` 表见 `tiny.VK` |
| `imeSetComposition(text, caret?)`, `imeCommit(text)`, `imeCancel()`, `.imeComposing`, `.textInputType` | |
| `executeCommand('Copy' \| 'Paste' \| 'SelectAll' \| ...)`, `contextMenuAction(action)` | |
| `devtools()` → DevToolsSession, `openDevTools()`, `remoteDebuggingUrl()` | |
| `url`, `title`, `loadingState`, `progress`, `isLoading`, `width`, `height`, `deviceScaleFactor`, `tooltip`, `isClosed` | 属性 |

### DevToolsSession
`send(method, params)` → Promise(result),CDP 错误 reject(`err.code` 是协议错误码,`err.method`);
`on(method, params => ...)`,`on('*', ...)`;`attach()` / `detach()` / `.attached`。

### Window
`new tiny.Window({ x, y, width, height, title, deviceScaleFactor, sizeIsLogical, parentHwnd, frameless, transparent })`、
`show(on)`、`move(x, y, w, h)`、`setTitle(t)`、`onClosing(fn)`、`close()`、`.handle`(HWND,BigInt)、`.view`、`.isClosed`;
事件 `closed`。

- `frameless: true`:没有标题栏和边框,但仍有任务栏按钮、Alt+F4 和最小化;不给 x/y 时居中在主显示器上。
- `transparent: true`:逐像素透明的分层窗口,页面没画的地方透出桌面(圆角可以由页面自己画)。隐含 frameless;第一帧画出来之前屏幕上什么都没有。
- `onClosing(fn)`:用户点 X / Alt+F4 / 任务栏关闭时先问一声,监听器返回 `false` 就不关——`close()` 和页面的 `window.close()` 不问。返回取消订阅的函数。

## 和 puppeteer / Playwright 的关系
它们驱动的是 Chrome;这里驱动的是一个 30 MB 的 DLL。要迁移的话:协议一样(CDP),
`view.devtools().send()` 对应 `page._client().send()`,但没有 browser/process 层:
一个 View 就是一个 target,`/json/new`、跨 target 的 `Target.*` 都不提供。

## 已知边界
- 内核没有合成器、媒体、WebGL 上下文之外的 GPU 路径:`requestAnimationFrame` 由 tick 驱动。
- 弹窗(`window.open` / `_blank`)默认拒绝;`alert/confirm/prompt/file chooser` 自动回答。
- 一个 View 的 `paint()` 缓冲是复用的;高 DPI 下按设备像素分配(200% 时 4 倍内存)。
- 插件和内核 CRT 不同:跨边界的内存都由各自的分配器释放(`tinyAllocString` / `tinyFreeString`),
  所以插件用 `/MT`、`/MD`、Debug 都可以。

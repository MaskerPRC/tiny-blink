# tiny API 设计 v0.1

> 定位：C ABI 的嵌入式 HTML UI 内核。参考 wke 的接口组织方式，但不照抄 ——
> wke 的历史包袱（隐式全局初始化、paint 与窗口耦合、JS 绑定生命周期不清、
> 无调试链路）全部在本设计中显式修正。

## 一、设计原则

1. **离屏优先（offscreen-first）**：`TinyWebView` 是纯渲染/输入/JS 核心，不依赖任何窗口系统；`TinyWebWindow` 只是其上的可选便捷层。嵌入自绘 UI、截图、测试都可以只用 core。
2. **显式生命周期**：`tinyInitialize` 显式传配置，可重复调用（引用计数）；销毁顺序有契约（webview → runtime）；use-after-destroy 返回明确错误码而不是崩溃。
3. **单线程显式泵（tick 模型）**：宿主拥有消息循环。core 层没有隐藏线程、没有隐藏定时器；`tinyWebViewTick` 一个入口驱动 blink 的任务/定时器/帧调度，返回"本 tick 发生了什么"（是否需要重绘、加载进度是否变化）。并发即错误：debug 版有线程检查。
4. **错误显式**：所有 API 返回 `tiny_status`；`tinyGetLastError` 带 code / file:line / message；log 回调从 runtime 建立第一天就通。
5. **调试一等公民**：`onConsoleMessage` 在 M2 就有；`tinyWebViewOpenDevTools` / CDP 远程调试端点是 M4 里程碑的核心交付。
6. **可测试性**：core 层可以无窗口跑（内存位图验证渲染结果），每个 API 都能写自动化冒烟。

## 二、分层

```
tiny.h（C ABI，稳定；C++ 包装可选）
 ├─ runtime 层   TinyRuntime      —— 进程级一次：日志/内存/ICU/线程契约
 ├─ core 层      TinyWebView      —— 离屏：渲染(JS/DOM/输入/加载)
 ├─ window 层    TinyWebWindow    —— 可选：Win32 便捷封装（core + 窗口 + 默认接线）
 └─ debug 层     DevTools/CDP     —— M4
```

依赖方向：window → core → runtime。禁止反向与跨层。

## 三、M2 交付的 API（骨架实现：window 层真实可用，core 的 blink 部分留待 M3 接线）

### runtime

```c
typedef struct TinyRuntime TinyRuntime;

typedef enum {
  TINY_LOG_DEBUG = 0, TINY_LOG_INFO, TINY_LOG_WARN, TINY_LOG_ERROR
} TinyLogLevel;
typedef void (*TinyLogFn)(void* user, TinyLogLevel level, const char* msg, const char* file, int line);

typedef struct {
  unsigned struct_size;      /* 版本化配置，前向兼容 */
  TinyLogFn log_fn;          /* 可空 */
  void*     log_user;
  TinyLogLevel log_level;
} TinyConfig;

tiny_status tinyInitialize(const TinyConfig* config);   /* 引用计数，可重复调 */
tiny_status tinyShutdown(void);
tiny_status tinyGetVersion(int* major, int* minor, int* patch, const char** tag);
tiny_status tinyGetLastError(const TinyError** out);    /* 只读，下一次调用前有效 */
```

### core（离屏 WebView）

```c
typedef struct TinyWebView TinyWebView;

/* delegate：全部可选（可空指针） */
typedef struct {
  unsigned struct_size;
  void* user;
  void (*on_loading_state)(void* user, int state /*0 idle,1 loading,2 done*/, int progress /*0..100*/);
  void (*on_title)(void* user, const char* utf8_title);
  void (*on_url)(void* user, const char* utf8_url);
  void (*on_cursor)(void* user, int cursor_id);        /* M3 */
  void (*on_console)(void* user, int level, const char* utf8_msg, const char* utf8_source, int line);
  void (*on_destroying)(void* user);
} TinyWebViewDelegate;

typedef struct {
  unsigned struct_size;
  int width, height;           /* 初始离屏尺寸 */
  int transparent;             /* 透明背景（M3+） */
  double device_scale_factor;  /* DPI 缩放（M3+） */
  const TinyWebViewDelegate* delegate;
} TinyWebViewConfig;

typedef struct {
  unsigned struct_size;
  int needs_paint;      /* 本 tick 后是否有新帧 */
  int loading_state;    /* 同 on_loading_state */
  int progress;
} TinyTickReport;

typedef struct {
  unsigned struct_size;
  void*  buffer;        /* BGRA，调用方分配 */
  int    width, height, stride_bytes;
  int    dirty_x, dirty_y, dirty_w, dirty_h;  /* out：脏矩形 */
} TinyPaintInfo;

TinyWebView* tinyWebViewCreate(const TinyWebViewConfig* config);
tiny_status  tinyWebViewDestroy(TinyWebView*);
tiny_status  tinyWebViewResize(TinyWebView*, int w, int h);
tiny_status  tinyWebViewTick(TinyWebView*, TinyTickReport* out /*可空*/);
tiny_status  tinyWebViewPaint(TinyWebView*, TinyPaintInfo* io);

/* 加载 —— M3 接线 blink 后生效；M2 返回 TINY_ERR_UNSUPPORTED */
tiny_status tinyWebViewLoadHTML(TinyWebView*, const char* utf8_html, const char* utf8_base_url);
tiny_status tinyWebViewStop(TinyWebView*);
tiny_status tinyWebViewReload(TinyWebView*);
tiny_status tinyWebViewRunJS(TinyWebView*, const char* utf8_source, char** out_result_json /*tinyFreeString 释放*/);
void        tinyFreeString(char* s);

/* 输入注入 —— M3 */
tiny_status tinyWebViewMouseEvent(TinyWebView*, int type /*0 down,1 up,2 move*/, int x, int y, int button /*0左1中2右*/, unsigned mods);
tiny_status tinyWebViewWheelEvent(TinyWebView*, int dx, int dy, int x, int y);
tiny_status tinyWebViewKeyEvent(TinyWebView*, int type /*0 down,1 up*/, unsigned vk, unsigned ch, unsigned mods);
tiny_status tinyWebViewFocusEvent(TinyWebView*, int focused);
```

### window 层（Win32 便捷封装）

```c
typedef struct TinyWebWindow TinyWebWindow;
typedef struct {
  unsigned struct_size;
  int x, y, width, height;
  const char* utf8_title;
  void* parent_hwnd;          /* 可空 */
  int  frameless;             /* 无边框（M2 保留字段） */
  const TinyWebViewDelegate* delegate;  /* 透传给内部 webview */
} TinyWebWindowConfig;

TinyWebWindow* tinyWebWindowCreate(const TinyWebWindowConfig* config);
tiny_status    tinyWebWindowDestroy(TinyWebWindow*);
TinyWebView*  tinyWebWindowGetWebView(TinyWebWindow*);   /* core 可拆出单独用 */
tiny_status    tinyWebWindowShow(TinyWebWindow*, int show);
tiny_status    tinyWebWindowMove(TinyWebWindow*, int x, int y, int w, int h);
/* 默认接线：WndProc → 输入注入；WM_PAINT ← tinyWebViewPaint；空闲定时器 → tick */
tiny_status    tinyWebWindowPumpOnce(void);              /* 泵一拍所有窗口（可集成进宿主循环） */
tiny_status    tinyWebWindowRunMessageLoop(void);        /* 阻塞到全部窗口关闭 */
```

### debug（M4 ✅ 已落地）

```c
typedef enum { TINY_DEVTOOLS_WINDOW, TINY_DEVTOOLS_REMOTE } TinyDevToolsMode;

/* 打开 DevTools 窗口 —— 由 tiny 自己的内核渲染前端（release 预编译产物），
 * 前端桥：DevToolsHost shim → 原生 __tinyEmbedder → WebDevToolsAgent。 */
tiny_status tinyWebViewOpenDevTools(TinyWebView*, TinyDevToolsMode);

/* 裸 CDP 会话（与窗口模式互斥：窗口模式接管 agent client）：
 * 必须在导航前 attach，否则 M49 的执行上下文注册不上。 */
typedef void (*TinyDevToolsMessageFn)(void* user, const char* utf8_json);
tiny_status tinyWebViewDevToolsAttach(TinyWebView*, TinyDevToolsMessageFn, void* user);
tiny_status tinyWebViewDevToolsDispatch(TinyWebView*, const char* utf8_json);
tiny_status tinyWebViewDevToolsDetach(TinyWebView*);

/* DevTools 的页面内覆盖层（"选择元素"悬停高亮 / "Paused in debugger" 横幅 /
 * 布局编辑器）由 tinyWebViewPaint 画在页面之上（Blink 的 inspector overlay 页，
 * 无合成器时由内核软件绘制，见 patches/0004、0005）；overlay 内容变化时
 * 下一次 tinyWebViewTick 置 needs_paint。横幅上的 Resume/Step 按钮照常响应
 * 鼠标。M49 协议里 HighlightConfig 的颜色是 DOM.RGBA 对象，不是 CSS 字符串。 */

/* REMOTE 模式与 GetRemoteDebuggingAddress 刻意 UNSUPPORTED：
 * 设计决策 = 无外部服务器依赖，调试一律走窗口自举。 */

/* 原生函数绑定（M6 ✅）：window[name] 的实参序列化为 JSON 数组传入 fn
 * （字符串/数字/布尔按 JSON 字面量，对象/数组用页面自己的 JSON.stringify，
 * 其余为 null），返回 JSON 值表达式（malloc，或宿主另有 CRT 时用 tinyAllocString）
 * 或 null；内核把返回值加括号后当表达式求值给页面；在上下文创建期或事后绑定均可。 */
typedef char* (*TinyBoundFn)(void* user, const char* args_json);
tiny_status tinyWebViewBindFunction(TinyWebView*, const char* name, TinyBoundFn fn, void* user);
/* 内核会自己 free() 的内存（TinyBoundFn 返回值、on_prompt / on_file_chooser 输出）：
 * 宿主和内核不共享 CRT 时（任何 Node.js 插件都是）用它分配，释放就发生在内核的堆里 */
char*        tinyAllocString(size_t size);

/* URL 加载（M5a ✅）：file:// 与 http://127.0.0.1（内核内建伺服）；
 * 真实外网 http(s) 见 M5b。 */
tiny_status tinyWebViewLoadURL(TinyWebView*, const char* utf8_url);

/* 诊断计数器：1=devtools embedder 消息数（自测用） */
tiny_status tinyGetStat(int id, long long* out_value);
```

### 错误码

```c
typedef enum {
  TINY_OK = 0,
  TINY_ERR_NOT_INITIALIZED, TINY_ERR_INVALID_ARG, TINY_ERR_WRONG_THREAD,
  TINY_ERR_HANDLE_DEAD, TINY_ERR_RUNTIME_MISMATCH, TINY_ERR_UNSUPPORTED,
  TINY_ERR_OUT_OF_MEMORY, TINY_ERR_INTERNAL,
} tiny_status;
```

## 四、wke 对照与差异说明

| wke | tiny | 差异 |
|---|---|---|
| wkeInitialize | tinyInitialize(TinyConfig) | 显式配置；引用计数；无隐藏全局副作用 |
| wkeFinalize | tinyShutdown | 确定性销毁顺序；句柄状态机防 use-after-destroy |
| wkeCreateWebView | tinyWebViewCreate | + delegate/tick/paint 三件套，离屏一等公民 |
| wkePaint(绑窗口) | tinyWebViewPaint(buffer) | pull 模型；脏矩形；stride 显式；不绑窗口 |
| wkeRunJS(返回字符串) | tinyWebViewRunJS | 结果 JSON 序列化；错误走错误通道不吞 |
| wkeOnLoadingFinish 等 | delegate on_loading_state | 完整状态机（idle/loading/done+progress） |
| wkeJsBindFunction | M6: tinyBindFunction | 类型化 marshal；生命周期文档化 |
| DevTools 基本残缺 | M4: OpenDevTools + CDP 端点 | 项目核心卖点 |
| （无） | on_console（M2 即通） | console.log 第一天可达宿主 |
| 隐式消息循环耦合 | tick 显式泵 | 宿主拥有循环；无隐藏线程/定时器 |

## 五、线程与生命周期契约

- **所有 API 必须在调用 tinyInitialize 的同一线程**（M49 blink 绑定主线程模型）；`TINY_ERR_WRONG_THREAD` 是一等错误。
- 销毁顺序：先全部 `tinyWebViewDestroy`（或 `tinyWebWindowDestroy`），再 `tinyShutdown`。
- **一个进程只能起来一次**：`tinyShutdown` 之后 `tinyInitialize` 返回 `TINY_ERR_UNSUPPORTED`（M49 Blink 的静态单例不能二次初始化）；要重来开新进程。
- `on_console` 的 `utf8_msg` 是 console.* 的**全部参数**用空格拼接（补丁 0006~0008；Blink 原版只给第一个）。
- delegate 回调发生在 tick/pump 内部（同线程），回调内允许调用非销毁类 API。
- `struct_size` 版本化所有配置/回调结构 → ABI 前向兼容。

## 六、里程碑映射（2026-11-14 更新）

- **M2** ✅ runtime+window+paint 骨架
- **M3** ✅ blink 接线 —— LoadHTML/LoadURL(file)/Tick/Paint(软件光栅)/鼠标键盘/标题回调
- **M4** ✅ DevTools —— CDP 会话层 + **自举 DevTools 窗口**（自家内核渲染前端，embedder 桥全双工）
- **M5a** ✅ file:// 与环回 http 加载器；**M5b** ✅ **WinHTTP 真网络层**（异步回调→发起线程泵、手动重定向 willFollowRedirect、net 错误映射、gzip 自动解压、系统代理/证书、cancel 安全）——10 项自测全绿
- **M6** ✅ tinyWebViewBindFunction（JSON marshal，上下文期/事后绑定均可）
- **M7** ✅ 首轮：8.9MB(UPX)/27.4MB RSS
- **M8** ✅ 32 测试 / 637 项 E2E 全绿（web 预设 ICU 数据下 651 项）
- **M9** ✅ 体积收口（icudtl.dat 裁到 6.9/1.8MB）+ 打包工具 + **Node.js 绑定**（`nodejs/tiny-blink`，见下）

## 七、交付形态与 Node.js 绑定（2026-11-30）

| 文件 | 大小 | 说明 |
|---|---|---|
| `tiny_full.dll` | 30.4 MB | 静态 CRT，只依赖系统 DLL；UPX `--best --lzma` → 8.9 MB（可选，杀软误报风险） |
| `icudtl.dat` | web 6.9 MB / gui 1.8 MB / full 10.2 MB | `tools/trim_icu.py` 纯 Python 重写 TOC；gui 预设没有 cnv/cjdict/定制排序 → GBK/Big5 页面、拼音排序不可用 |
| `natives_blob.bin` / `snapshot_blob.bin` | 0.4 + 0.6 MB | V8 启动数据，放 exe 或 dll 旁 |
| `devtools_fe/`（可选） | 4.6 MB | 只有 `tinyWebViewOpenDevTools` 需要；`TINY_DEVTOOLS_FE` 可指路 |

`py -3 tools\package.py <out> [--preset web|gui|full] [--upx] [--devtools] [--sdk] [--nodejs]`：`--sdk`
附 `tiny.h`/`tiny_full.lib`/CMakeLists.txt（demo 独立 CMake 构建验证过）；`--nodejs` 把内核放进 Node 包的 `tiny/`。

30MB 的账（map 实测）：V8 4.3、Blink 生成代码 3.0、Blink core 6.2、platform 0.9、modules 1.5、
bindings+web 0.6、Skia 1.5、ICU 代码 1.0、sqlite 0.5、图片解码 0.4、gpu 0.35、CRT 0.5、自有代码 0.14。
miniblink 的 5MB 是整个砍掉 ICU 和 modules 换来的；本项目功能全留。还能瘦的杠杆（未做）：
cjdict/中日韩排序规则（-2.9MB）、WebSQL/sqlite（-0.55MB）、WebGL/angle/gpu 死代码（-0.85MB，要改 Platform.h 重编）、
`/Os` 或 `/LTCG`（全量重编数小时）。

**Node.js 绑定** `nodejs/tiny-blink/`：N-API 插件（`src/addon.cc`，纯 C N-API，`node-gyp rebuild`，200KB）+
`index.js`（EventEmitter `View`、Promise 化 `load()`/`waitFor()`、`devtools()` CDP 会话、零依赖 PNG、
原生 `Window`、16ms pump）+ 四个例子 + `test/run.js`（25 项）。内核回调进队列、调用返回后再派发，所以
handler 里可以回头调 View；**例外** CDP 报文同步派发（调试器暂停期间内核在 tick 里转自己的循环，`Debugger.paused`
必须在那个循环里被回应）；页面 → Node 的 bind 调用本来就是同步的。两个 V8（内核 4.9 静态链接 + Node 自带）
同线程各用各的 isolate，互不干扰。M49 协议老：控制台走 `Console.messageAdded`（会话层再 emit 成
`Runtime.consoleAPICalled`），没有 `Runtime.exceptionThrown`/`Target.*`/`/json/new`。

**已知边界（如实记录）**：on_console/on_cursor/on_url 委托已声明未触发；tinyWebViewStop 返回 UNSUPPORTED；线程真身修复后 lazy 面板 XHR 丢包根因已除（按发起线程投递），MemoryCache 清理钩子待补。

## 八、nanoblink：精简变体（2026-11-30）

同一棵树、同一套补丁、同一份 `tiny.h` 和 C ABI，第二个产物 `tiny_nano.dll` / `tiny_nano.lib`：
链接名从 `tiny_full` 换成 `tiny_nano` 即可，头文件、调用序列、错误码、DevTools/CDP 全部不变。
构建：`source tools/env.sh && gn_nano && ninja -C "$CR/out/nano" -j4 tiny_nano tiny_hello_nano tiny_e2e_nano`；
打包：`py -3 tools\package.py <out> --variant nano [--preset gui|web|full] [--devtools] [--sdk] [--nodejs] [--upx]`
（nano 默认 ICU 预设是 gui，1.8MB）；Node 包换内核：`npx node-gyp rebuild -- -Dkernel=tiny_nano`。

| | tiny_full | tiny_nano |
|---|---|---|
| DLL | 30.4 MB | 24.5 MB（UPX 7.8 MB） |
| 页面里没有的对象（`typeof` 为 `"undefined"`） | — | `indexedDB`、`WebGLRenderingContext`/`webGL` canvas 上下文、`AudioContext`、`webkitRTCPeerConnection`/`getUserMedia`、`openDatabase`、`webkitRequestFileSystem`、`speechSynthesis`、`Notification`、`serviceWorker`、`caches`、`MediaKeys`/EME、`MediaSource`、`requestMIDIAccess`、`navigator.geolocation`/`permissions`/`credentials`/`gamepads`/`vibrate`/`getBattery`、`DeviceOrientationEvent` 等 43 个功能域（清单 `src/nano_modules.gni`） |
| 不变 | 渲染/CSS/字体/SVG/XSLT/canvas2d/编辑+IME/storage/fetch/XHR/WebSocket/crypto/encoding/workers/定时器/窗口层/剪贴板/console/bind/CDP/DevTools | 同左 |

对页面的要求相应简单：凡是不碰上面那张表的应用，两个 DLL 可以互换；需要 IndexedDB 的应用请留
localStorage（nano 保留了）或走宿主侧存储。inspector 的 Application/Resources 面板里 IndexedDB/WebSQL/
Service Workers 等条目为空，且前端启动时会对这些域发 `Database.enable`/`IndexedDB.enable`/
`CacheStorage.requestCacheNames`，在控制台留下 6 条 "handler is not available" 的 error —— 前端探测
行为，不是内核 bug（E2E 按域名过滤）。

## 九、窗口层 v0.4：无边框 / 逐像素透明 / 关闭否决（2026-12-05）

C ABI 升到 0.4（新增字段都追加在结构体末尾；`TinyWebWindowConfig` 仍要求 `struct_size` 精确相等）。
起因是把 Windows 安装程序界面从 miniblink 搬过来：它要的是 `wkeCreateWebWindow(WKE_WINDOW_TYPE_TRANSPARENT)`
—— 无边框、逐像素透明，页面自己画圆角，前置动画期间透出桌面。

| | |
|---|---|
| `TinyWebWindowConfig.frameless` | 原为保留字段。1 = `WS_POPUP \| WS_MINIMIZEBOX \| WS_SYSMENU`：没有标题栏和边框，但仍有任务栏按钮、Alt+F4、最小化。不给 x/y 时居中在主显示器的工作区（`CW_USEDEFAULT` 对 popup 没有意义，会落在左上角） |
| `TinyWebWindowConfig.transparent` | 1 = `WS_EX_LAYERED`，**隐含 frameless**（分层窗口的画面覆盖整个窗口，画不了标题栏）。视图建成 transparent（§七 的 `TinyWebViewConfig.transparent`）；`WM_PAINT` 不再 BitBlt，而是 `UpdateLayeredWindow(AC_SRC_ALPHA)` 把后备缓冲直接当作窗口画面 —— Blink 画的就是预乘 BGRA，正是它要的。第一帧画出来之前屏幕上什么都没有 |
| `TinyWebViewDelegate.on_window_closing` | **用户**要求关窗（标题栏 X / Alt+F4 / 任务栏）时问宿主：返回 1 放行，0 留着（通常先确认、稍后再 `tinyWebWindowDestroy`；回调里直接销毁也安全）。只对归 `TinyWebWindow` 的视图询问；页面的 `window.close()` 走 `on_close`，不经过它 |
| `UiHooks.view_needs_paint`（内部） | 任何一次 `tinyWebViewTick` 报告了新帧，就让它所属的窗口失效重绘，不管这次 tick 是谁发起的。此前只有窗口自己的 WM_TIMER tick 会触发重绘，宿主先 tick 就把窗口「冻」在首帧（docs/00 #63） |

`WM_SIZE` 里改完视图尺寸会**立刻**重画一次（tick + `UpdateWindow`）：分层窗口在下一帧之前保留着旧尺寸的画面，
交给定时器会有一帧旧画面（全屏动画收缩成卡片时闪一下）。

**没做、由宿主拿 HWND 自己做的**（安装器插件就是这么用 miniblink 的）：最小化、拖动（`SC_MOVE`）、置顶、窗口图标。

Node 绑定：`new tiny.Window({ frameless, transparent })`、`win.onClosing(fn)`（监听器返回 `false` 不关；`close()` 和
页面的 `window.close()` 不问）。`closing` 回调要同步拿到答案，所以它和 CDP 报文一样在内核调用里直接派发，不走事件队列。

**验证**：`tiny_e2e` 新增 `window_layer`（样式、几何、窗口将呈现的那一帧的透明度、关闭否决、`window.close()` 不否决、
v0.3 的 delegate 不被询问、默认窗口不变、宿主 tick 后窗口失效）—— C++ E2E 36 测试 / 702 项、Node 包 25 项全绿。
真实上屏的透明效果靠「内核自己开的不透明背景窗 + 叠在上面的圆角窗」截图确认（docs/00 #64）。

**x86 构建**（给必须是 32 位的宿主，NSIS 插件就是）：`source tools/env.sh && gn_x86 && ninja -C "$CR/out/x86" -j12 tiny_full tiny_hello_full tiny_e2e`，
打包 `tools/package.py <out> --arch x86 --preset gui`。同树同补丁同源码，只多一个 out 目录；首次全量 9764 步 / 18 分钟
（i9-14900KF，-j12）一次通过；C++ E2E 在 x86 上与 x64 逐项一致（36 测试 / 702 项）。`tiny_full.dll` x86 **22.0 MB**（x64 30.4 MB），
Node 绑定仍然只有 x64。

## 十、DevTools 窗口（2026-12-05 修订，12-07 补外观 / 默认缩放 / F12）

- **尺寸**：按 CSS 像素取 1200×800（小屏取工作区的 85%），居中。原来写死 1000×700 **物理**像素：150% 的屏上只剩约 667×467 个 CSS 像素，三栏挤成一团。（12-07 起改为「1200×800 × 打开时的缩放」，并贴着被检页面放，见下。）
- **缩放**：和 Chrome 的 DevTools 一样，Ctrl + `+` / `-` / `0`（步进 0.33…3）。M49 前端自己没有缩放；实现是让前端的一个 CSS 像素覆盖更多设备像素（device scale × 缩放），被检页面不受影响。脚本在 `__tinyEmbedder` 注入之后装进前端文档，经 `tinySetZoom` 回到内核。
- **部署**：前端目录与远程调试服务器统一（`TINY_DEVTOOLS_FE` → DLL 旁 → exe 旁 → 源码树 `out\devtools_fe`），打包时带上 `devtools.js` 和 `Images/`。此前没有源码树就打不开（docs/00 #66、#68）。
- **现代前端：在后端补兼容（2026-12-06）**。内核后端报 Protocol-Version 1.1；今天 Chrome 的 DevTools 前端启动时调的 78 个方法里 45 个这里没有，页面日志又只走 `Console.messageAdded`（现代前端不再监听）—— 直接接上去，元素 / 网络 / 堆快照能看，控制台却是空的。现在内核里有一层协议兼容：`src/tiny_compat.{h,cc}`，**只作用于远程会话**，内核里只有收发两路加会话挂接/脱离共 5 处调用，内置的 M49 前端和宿主回调不经过它。它把控制台输出译成现代事件、给缺失的方法按形状补应答、翻译改了形状或搬了域的命令，并给晚到的客户端报告执行上下文（细节与实测见 docs/00 #69–#71）。
  - **怎么用**：系统 Chrome 打开 `chrome://inspect/#devices` → 勾 Discover network targets → Configure 里加 `127.0.0.1:<远程调试端口>` → 目标出现后点 inspect。
  - **实测（Chrome 158）**：控制台（含页面加载时的输出、在提示符里求值）、元素与样式、网络、源代码可用。Lighthouse / Performance 面板依赖这里没有的域（Tracing 之外的性能域、Storage、Audits 的新接口），能打开但出不了结果；前端内部还剩 4 条 `Runtime.compileScript` 的报错，是新版控制台求值的第一次尝试，失败后自动退回 `Runtime.evaluate`。
  - 自己写了 CDP 客户端的宿主不受影响：只有「只开 Runtime、不开 Console」的远程客户端才按现代前端对待；开了 `Console.enable` 的客户端收到的和以前一模一样。
- **默认缩放 125%**（2026-12-07）：没人改过缩放时窗口开在 125%，Ctrl + `0` 回 100%。量过才定的：5K 屏配 Windows 的 150%，12 CSS px 的字只有 96 dpi 屏上三分之二的物理大小；用户自己 Chrome 里的 DevTools 正是缩放到 125% 用的（配置里 zoom level 1.2239）。缩放档位从当前档起步（原来写死从 100% 起步，开着 125% 按 `+` 会跳回 110%）。窗口尺寸跟着缩放走：1200×800 个布局像素 × 缩放。
- **位置**（2026-12-07）：贴着被检页面开 —— 显示器右边放得下就放右边，放得下才放左边；两边都放不下整个宽度就挑宽的一边、收窄到放得下为止（最窄 760 个布局像素）；连最窄都放不下，或者页面没有自己的窗口（宿主自己嵌入的视图），才居中。顶边与页面齐平，不出工作区。用户关窗口时的位置和尺寸照旧优先（进程内记得）。被检窗口还没显示出来也算数：窗口已经有它将出现的位置。页面还在加载时先不开：等加载完成再按页面的最终位置放（安装器界面的启动脚本会把自己的窗口挪到中间），最多等 1.5 秒。
- **跟着页面窗口走**（2026-12-07）：只等加载完成还不够。真实的安装器先全屏当启动画面，加载完了才把自己缩成 1320×930 的小窗口 —— 这时 DevTools 已经按全屏的页面居中开好，于是压在小窗口上面。现在页面窗口一动（移动或改尺寸），DevTools 就按新的页面位置重新贴一遍，像停靠面板一样。**用户自己挪过 DevTools 窗口之后就不再跟**，停在该停的地方（关了重开也回到那儿，见上一条的「位置照旧优先」，所以之后也不跟）。页面最小化时不动它，页面回来再跟；DevTools 自己被最小化期间也不挪它（挪的只会是图标位置），还原之后的下一拍再贴到页面旁边 —— 最小化和还原都不算用户挪的。实现：窗口层在 `WM_WINDOWPOSCHANGED`（移动、改尺寸、最小化、还原都算，只改 Z 序不算）里通知视图；内核重放一遍默认位置，自己摆的那一下不算用户挪的。没被用户挪过的窗口关掉时不记位置 —— 跟着页面走到哪儿不是用户选的地方。位置一律按**整窗**算（标题栏和边框也放得下才算放得下，否则贴到底边时底下有一截压在任务栏后面）。回归：`devtools_window_beside` 后半（21 项）、`devtools_window_minimised`（13 项）、`devtools_window_moved`（13 项）。
- **F12 开关、关了能重开**（2026-12-07）：窗口右上角的 X 或 F12 关掉之后，F12 再开。只对「宿主给它开过 DevTools 的页面」生效 —— 头一次仍然得宿主调 `tinyWebViewOpenDevTools`，页面有没有 DevTools 由宿主决定。在 DevTools 窗口里按 F12 也是关它，和 Chrome 一样。关闭是投递 `WM_CLOSE`：按键正走在那个窗口自己的消息里，不能当场销毁。缩放、位置、前端存过的设置都是进程内记得（安装器跑一次就退出，够用；跨进程落盘没做）。
- **外观**（2026-12-07）：按今天 Chrome DevTools（158）的实测值换了一层皮，前端文件一个字节没动。`tools/devtools_theme/tiny_theme.{js,css}`，`tools/package.py --devtools` 放进 `devtools_fe/`，内核在 `inspector.html` 的 inspector.js 元素之后注入脚本（那个目录里有才注入）。脚本包住 `WebInspector.appendStyle`，前端每建一个 tree scope（文档或 shadow root）就往里放一份样式；每个选择器自动加三个 `:not(.tiny-theme)` 提权，所以和样式表先后无关，压得过前端自己的规则（含它的暗色规则）。亮/暗两套都是 Chrome 的设计令牌（色值与尺寸是量出来的，不是估的）。主题是纯数据：改完 CSS 重开 DevTools 窗口就生效，不用重编内核。源码树里测试加载的那份前端（`out\devtools_fe`）由 `tools/sync_src.py` 顺带放进这两个主题文件，和包里的一致 —— 没有哪条路会加载到不带主题的前端（docs/00 #79）。
- **窗口标题**（2026-12-07）：`Developer Tools`，前端报来被检页面后变成 `Developer Tools - <url>`（`inspectedURLChanged`），和 Chrome 的叫法一致；原来是 `tiny-blink devtools`。

# tiny-blink

从 Chromium 49 官方源码包里，用**可重放的脚本**把 Blink + V8 抽成一个 Windows 单 DLL 的 HTML GUI 内核。

对标 [miniblink](https://github.com/weolar/miniblink49)，两点不同：构建过程可复现（原味源码包 + 补丁 + 脚本，换台机器能重放出同样的 DLL），以及 DevTools 从第一天起就是一等公民（内置 DevTools 窗口、CDP 会话、远程调试）。

| 产物 | 体积 | 说明 |
|---|---|---|
| `tiny_full.dll` x64 | 30.4 MB | 功能完整版；静态 CRT，只依赖 Windows 系统 DLL |
| `tiny_full.dll` x86 | 22.0 MB | 给必须是 32 位的宿主用（如 NSIS 插件） |
| `tiny_nano.dll` x64 | 24.5 MB | 精简版：去掉 43 个功能域，其余与 full 完全一致（见[精简版](#精简版-nanoblink)） |

运行时另需 `icudtl.dat`（gui 预设 1.8 MB / web 预设 6.9 MB）和 V8 的两个启动数据文件（共 1 MB），都放在 exe 或 DLL 旁。`--upx` 可选，压缩后 full 8.9 MB / nano 7.8 MB。

## 它适合做什么

桌面软件的 HTML 界面、安装程序界面、内嵌或离线页面 —— 需要真实浏览器内核来排版和交互，但不想带上 Electron/CEF 的体积和进程模型。

**它不是通用浏览器。** 引擎是 Chromium 49（2016 年初），所以不支持 TLS 1.3 和后来的 Web API，面向现代公网站点会有一系列兼容问题。

## 能力

| | |
|---|---|
| 内核 | Blink 49 + V8 4.9 + Skia，软件绘制，单进程，主线程契约明确（跨线程调用返回 `TINY_ERR_WRONG_THREAD`） |
| 页面 | CSS / 布局 / 字体、SVG、canvas 2D、编辑与输入法、`localStorage` / `sessionStorage`、`fetch` / XHR / WebSocket、`crypto.subtle`、workers、定时器 |
| 网络 | WinHTTP：http / https、cookie、重定向、超时、取消；另有 `file:`、`data:`、`blob:` |
| 窗口 | 原生窗口、无边框、逐像素透明、关闭否决（`on_window_closing`）、按 CSS 像素定尺寸、高 DPI |
| 宿主互通 | `RunJS` 取结果、`tinyWebViewBindFunction` 把宿主函数绑给页面（JSON 往返）、console / 标题 / 加载状态回调、截图（BGRA 缓冲）、鼠标 / 键盘 / 滚轮 / 输入法注入 |
| DevTools | 内置 DevTools 窗口（F12 开关、Ctrl + `-` / `+` / `0` 缩放、贴着页面停靠并跟随移动）、宿主自持的 CDP 会话、远程调试（`chrome://inspect` 直接连，含现代 Chrome DevTools 前端的协议兼容层） |
| Node.js | N-API 插件：离屏 `View`、CDP 会话、原生 `Window`、零依赖 PNG 输出 |

## 用法

### C / C++

```cpp
#include <cstdio>
#include <cstring>
#include <windows.h>
#include "tiny.h"

static void OnLog(void*, TinyLogLevel lv, const char* msg, const char* file, int line) {
  const char* tag = lv == TINY_LOG_ERROR ? "ERROR" : lv == TINY_LOG_WARN ? "WARN" : "INFO";
  fprintf(stderr, "[tiny][%s] %s (%s:%d)\n", tag, msg ? msg : "", file ? file : "", line);
}

int main() {
  TinyConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.struct_size = sizeof(TinyConfig);
  cfg.log_fn = &OnLog;
  cfg.log_level = TINY_LOG_INFO;
  if (tinyInitialize(&cfg) != TINY_OK) return 2;

  TinyWebWindowConfig wc;
  memset(&wc, 0, sizeof(wc));
  wc.struct_size = sizeof(TinyWebWindowConfig);
  wc.width = 1000;
  wc.height = 600;
  wc.size_is_logical = 1;           /* CSS pixels; the kernel applies the DPI scale */
  wc.utf8_title = u8"tiny-blink";
  TinyWebWindow* win = tinyWebWindowCreate(&wc);
  if (!win) return 3;
  tinyWebWindowShow(win, 1);

  TinyWebView* view = tinyWebWindowGetWebView(win);
  tinyWebViewLoadHTML(view,
      u8"<body style='font:16px sans-serif'><h1>tiny-blink</h1><p id=out></p></body>",
      "http://app.local/");
  tinyWebViewRunJS(view, "document.getElementById('out').textContent = 6 * 7", nullptr);

  tinyWebWindowRunMessageLoop();    /* blocks until the window is closed */

  tinyWebWindowDestroy(win);
  tinyShutdown();
  return 0;
}
```

链接 `tiny_full.lib`（随 `--sdk` 包产出），把 `tiny_full.dll`、`icudtl.dat`、`natives_blob.bin`、`snapshot_blob.bin` 放在 exe 旁。完整契约见 [docs/01-API设计.md](docs/01-API设计.md)，可运行的例子见 [demos/baidu-search](demos/baidu-search)（含无头截帧 `--shot`）。

离屏渲染不需要窗口：`tinyWebViewCreate` → `tinyWebViewTick` → `tinyWebViewPaint`（BGRA 缓冲），见 Node 例子的截图部分。

### Node.js

```bat
py -3 tools\package.py nodejs\tiny-blink --preset web --nodejs   :: 把内核放进包目录
cd nodejs\tiny-blink && npm install                               :: node-gyp 编译插件
node examples\screenshot.js
```

```js
const fs = require('fs');
const tiny = require('./nodejs/tiny-blink');   // 包没有发布到 npm，按相对路径引用

async function main() {
  const view = new tiny.View({ width: 960, height: 540 });
  await view.load('data:text/html;charset=utf-8,<h1>hello</h1>');
  console.log(view.eval('6 * 7'));          // 42
  fs.writeFileSync('shot.png', view.toPNG());
  view.close();
  tiny.shutdown();
}

main();
```

详见 [nodejs/tiny-blink/README.md](nodejs/tiny-blink/README.md)（4 个例子：截图、取数、CDP 含断点、原生窗口）。Node 绑定只有 x64。

## 从源码构建

整条链路是「官方源码包 → 打补丁 → 拷入 `src/` → gn → ninja」，源码树本身不进本仓库（`.gitignore` 掉 `vendor/`），仓库里只有补丁和脚本。

**环境**：Windows x64；Visual Studio 2015（M49 的官方工具链）+ Windows SDK **10.0.10240.0**（补丁 0001 把工具链钉死在这个版本，可用 `TINY_WIN10_SDK_VERSION` 覆盖）；Python 3（跑本仓库的脚本）和 Python 2.7（跑 Chromium 树内的脚本）；Git Bash。磁盘预留 50 GB 以上。

**1. 源码树**：下载官方包并解压到 `vendor/chromium-49.0.2623.112/`。

```
https://commondatastorage.googleapis.com/chromium-browser-official/chromium-49.0.2623.112.tar.xz   (496 MB)
tar -xJf chromium-49.0.2623.112.tar.xz -C vendor/        # xz 格式；解压时的 symlink 报错只涉及用不到的目录
```

**2. 构建工具**（都不进系统 PATH，各自放好位置）：

- Python 2.7.18 → `vendor/tools/python27/`（官方 MSI 解包即可，不要安装到系统）
- ninja 1.10.x → `vendor/tools/ninja/`
- `gn.exe` → 源码树的 `buildtools/win/gn.exe`：该目录下有 `gn.exe.sha1`，文件内容就是对象名，从 `https://storage.googleapis.com/chromium-gn/<sha1>` 下载

**3. 打补丁、取代码生成器、拷入内核源码**：

```bash
source tools/env.sh                       # 设好 PATH / CR 等变量，并定义 gn、gn_nano、gn_x86
echo "# placeholder for standalone-tree build" > "$CR/build/config/gclient_args.gni"   # 源码包不带 gclient hooks
py -3 tools/apply_patches.py              # patches/ 下全部补丁，幂等
py -3 tools/fetch_bindeps.py              # bison / gperf：源码包不含二进制，按 DEPS 钉死的版本下载
py -3 tools/sync_src.py                   # src/ demos/ → 源码树内的 tiny/
```

**4. 生成与编译**：

```bash
mkdir -p "$CR/out/smoke"
cat > "$CR/out/smoke/args.gn" <<'EOF'
is_debug = false
target_cpu = "x64"
root_extra_deps = [ "//tiny:tiny_full", "//tiny:tiny_hello_full", "//tiny:tiny_e2e" ]
EOF
(cd "$CR" && gn gen out/smoke)
ninja -C "$CR/out/smoke" -j8 tiny_full tiny_hello_full tiny_e2e
"$CR/out/smoke/tiny_hello_full.exe" --selftest      # SELFTEST PASS / EXIT=0
```

全量约 8000 个编译步骤。`src/` 是仓库里的正本，改动后先 `py -3 tools/sync_src.py` 再 ninja。**不要用 `ninja -t clean <目标>`**：它会把该目标整个依赖闭包的产物都删掉。

**DevTools 前端**（只有 `tinyWebViewOpenDevTools` 需要）由树内的 `third_party/WebKit/Source/devtools` 预编译成单文件，命令见 [docs/00](docs/00-选型与总体计划.md) 的 M4；产物在 `$CR/out/devtools_fe/`。

**5. 打包**：

```bash
py -3 tools/package.py out/dist --preset gui --devtools --sdk
```

`--preset` 是 ICU 数据预设（`gui` 1.8 MB：桌面界面够用；`web` 6.9 MB：含转码表和中文断词，GBK / Big5 页面和拼音排序需要它；`full` 10.2 MB）；`--sdk` 附 `tiny.h`、导入库、示例和一个 `CMakeLists.txt`；`--upx` 压缩 DLL（杀软误报风险）；`--arch x86` 取 `out/x86` 的产物。

## 精简版 nanoblink

同一棵源码树、同一套补丁、同一份 `tiny.h` 和 C ABI，第二个产物 `tiny_nano.dll`：

```bash
source tools/env.sh && gn_nano            # 写 out/nano/args.gn 并 gn gen
ninja -C "$CR/out/nano" -j8 tiny_nano tiny_hello_nano tiny_e2e_nano
py -3 tools/package.py out/dist-nano --variant nano --devtools
```

相比 full，页面里少了 43 个功能域（清单在 [`src/nano_modules.gni`](src/nano_modules.gni)）：WebGL、WebAudio、IndexedDB、WebSQL、FileSystem、getUserMedia / WebRTC、WebSpeech、EME / MSE、ServiceWorker / CacheStorage、WebMIDI，以及推送、通知、后台同步、地理围栏、权限、凭证、游戏手柄、各类传感器等 —— 对应的 `window` 属性是 `undefined`。渲染、CSS、SVG、XSLT、canvas 2D、编辑、存储、fetch、WebSocket、crypto、workers、窗口层、CDP、DevTools 都不变。凡是不碰这些 API 的页面，两个 DLL 可以互换。

所有改动都包在 `#if !defined(TINY_NANO)` 里，full 看到的代码与没有精简版时逐字相同。

**32 位**：`source tools/env.sh && gn_x86 && ninja -C "$CR/out/x86" -j8 tiny_full tiny_hello_full tiny_e2e`，同树同补丁，只多一个 out 目录。

## 测试

| | |
|---|---|
| `tiny_hello_full.exe --selftest` | 冒烟：渲染出非单色像素、JS 求值、点击、标题回调、CDP 往返、bind、`file://`、DevTools 窗口、真网络 |
| `tiny_e2e.exe --remote 0` | 公开 C API 驱动的端到端套件：**46 个测试 / 917 项检查**，覆盖布局、字体、表单控件、滚动、键盘与输入法、剪贴板、鼠标、导航、iframe、window.open、存储、cookie、XHR / fetch、定时器、多视图生命周期、CDP（含调试器断点与单步）、内置 DevTools 窗口、远程调试、窗口层 |
| `node test/run.js` | Node 绑定：**25 项** |

E2E 里的网络用例需要本地静态服务：先 `py -3 tools/devserver.py 8765`，再在 `out/smoke` 下运行 `./tiny_e2e.exe --remote 0`（`--only a,b` 可只跑指定测试，`--list` 列出全部）。`--remote 0` 让远程调试监听一个空闲端口，相应的用例才会跑。

## 仓库结构

```
src/                 内核源码（仓库里的正本，经 tools/sync_src.py 拷进源码树）
  tiny.h             C ABI，版本 0.4 —— 唯一的公开头文件
  tiny_blink.cc      Blink 引导、视图、输入、绘制
  tiny_window*.cc    Win32 窗口层（无边框 / 分层透明 / 关闭否决）
  tiny_net.cc        WinHTTP 网络层；tiny_loader.cc 资源加载；tiny_ws.cc 远程调试的 WebSocket 服务
  tiny_devtools.cc   DevTools 窗口；tiny_compat.cc 现代 DevTools 协议兼容层
  nano_modules.gni   精简版要移出的功能域清单
  examples/          自测与端到端套件（纯 C API 驱动，无截图）
patches/             对 Chromium 源码树的全部修改（0001–0044，逐文件）
tools/               env.sh、apply_patches / make_patch(es)、sync_src、fetch_bindeps、trim_icu、package、devserver
tools/devtools_theme/  内置 DevTools 窗口的外观（纯 CSS/JS 数据，不改前端文件）
nodejs/tiny-blink/   Node.js 绑定（N-API 插件 + 包装层 + 例子 + 测试）
demos/baidu-search/  C++ 宿主示例
docs/                选型与总体计划（含 80 条施工坑台账）、API 设计契约
```

## 已知边界

- 引擎停在 Chromium 49：没有 TLS 1.3，没有之后的 Web API；面向现代公网站点不是它的定位。
- 所有调用必须在调用 `tinyInitialize` 的那个线程上；`tinyShutdown` 之后同一进程内不能再初始化（Blink 的静态单例不能二次初始化，会返回 `TINY_ERR_UNSUPPORTED`）。
- `tinyWebViewStop` 返回 `TINY_ERR_UNSUPPORTED`（声明了，尚未接通）。
- 精简版：DevTools 的 Application 面板启动时会探测 IndexedDB / WebSQL / CacheStorage，控制台里会留下几条 "handler is not available" 的错误，属于前端探测行为。

## 许可

本仓库自身的代码尚未声明许可。它构建出来的二进制包含 Chromium 49 的 Blink、V8、Skia、ICU 等第三方组件，遵循各自的开源许可（BSD 风格）；参考实现 miniblink49 为 Apache-2.0，其代码不在本仓库中。

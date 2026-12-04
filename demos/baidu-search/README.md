# baidu-search —— tiny-blink 渲染演示

用 tiny 内核（Chromium 49 Blink + V8 抽取版）渲染一个简版百度搜索页。

## 文件

- `baidu.html` 页面本体（顶部导航 / logo / 搜索框 / 热榜 / 二维码卡 / 页脚，纯 CSS 无外链资源）
- `main.cc` 宿主程序：创建 1000x560 窗口，file:// 加载页面

## 交互

- 搜索框可打字，点「百度一下」更新标题与左下角状态条（JS 事件全走真实 DOM）
- 热榜链接 hover 变色（CSS :hover 由 Blink 样式引擎驱动）

## 用法

```
demo_baidu.exe                      # 交互窗口
demo_baidu.exe --shot out.bmp       # 无头：渲染 1.5s 截帧存 BMP + 自动断言
```

`--shot` 会检查：paint 成功 / 帧内不同像素 > 5000 / 主题蓝（#4e6ef2）像素 > 3000 —— 打印 `DEMO PASS/FAIL`。

## 构建

宿主构建系统会同步本目录进 chromium 树（`tiny/demos/baidu-search/`），
target：`//tiny:demo_baidu`（见 `src/BUILD.gn`）。baidu.html 需与 exe 同目录。

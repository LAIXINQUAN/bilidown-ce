# 接口契约（改代码前必读）

## 编译
- 编译器：clang++ ≥ 17，UCRT 目标（llvm-mingw 或 LLVM 官方 Windows 包均可）
- 构建：仓库根目录 `build.bat`（递归扫 `src\**\*.cpp` 生成响应文件后一次性编译，静态链接单 exe）
- 语言标准 C++23，但**不要用 `std::ranges` 算法**（llvm-mingw 的 libc++ 该头不完整，`std::ranges::sort` 编译失败）。`<format>`、`<expected>`、`<span>`、`<string_view>` 可用。
- 字符集：源码 UTF-8（`-fexec-charset=UTF-8 -finput-charset=UTF-8`），Windows API 用宽字符（`-municode`），入口 `wWinMain`。
- 一律 `#include "core/base.h"` 起手；include 路径根 = `src`。
- 不抛异常跨模块：错误用返回值 + 错误串传递。

## 命名空间
全部在 `namespace bd { }` 内。UI 子命名空间 `bd::theme`。

## 线程模型
- UI 线程只有一条：Win32 消息循环 + D2D 渲染。
- 工作线程：解析（网络）、下载、ffmpeg 混流。
- 跨线程回 UI 用 `Shell::get().postUi([]{ ... })`，禁止在工作线程直接改 `AppState`。

## 依赖方向（禁止反向 include）
```
core/  (base, str, md5, log, json, http, http_dl, settings, qr, crash, update)  ← 不依赖任何上层
bili/  (wbi, api, model)      ← 依赖 core
dl/    (downloader, ffmpeg, extras, tasks_store) ← 依赖 core, bili/model.h
ui/    (theme, d2d, widgets, pages, shell, dlpage, aboutdlg, batchdlg, covercache, tray)
                              ← 依赖 core, bili/model.h, dl/downloader.h, dl/extras.h
app/   (main.cpp)             ← 依赖 ui/shell.h
```

## 模块职责

| 目录 | 内容 |
|---|---|
| `core/` | 基础层：字符串/编码、md5、日志、JSON、HTTP（含分片下载 `http_dl`）、配置读写、二维码渲染、崩溃处理、更新检查 |
| `bili/` | B 站接口：`wbi` 做签名，`api` 封装解析/播放地址/字幕/弹幕/登录，`model` 是纯数据结构 |
| `dl/` | `downloader` 负责队列/分片/续传/改名调度，`ffmpeg` 定位与子进程，`extras` 出封面弹幕字幕 nfo mp3，`tasks_store` 落盘任务列表 |
| `ui/` | `theme` 配色、`d2d` 绘制封装、`widgets` 自绘控件、`pages` 搜索/账户/设置三页 + 确认卡、`dlpage` 下载页、`aboutdlg` / `batchdlg` 浮层、`shell` 集成与状态机、`tray` 托盘 |
| `app/` | `main.cpp` 入口 |

## 关键常量
- 主题色 `#33a06f`；左菜单宽 50px、背景 `#eaeaea`、图标 `#626266`、激活色 `#33a06f` + 激活底 `#d2d2d2`（34×34 圆角 6.5px）；标题栏高 28px。
- 搜索框：宽 54%、高 44px、居中、上边距 140px、圆角 8px、边框 `#b9b9b9`、聚焦边框 `rgba(51,160,111,.6)`。
- 默认画质 `qn=16`（360P），audio `64`；登录后 80 / 192。
- B站 API base：`https://api.bilibili.com`，Referer `https://www.bilibili.com`，UA 用 Chrome 桌面 UA。
- `fnval=4048` 取 DASH；`fourk=1`；`fnver=0`。
- 空间/搜索类接口要走 wbi 签名（`wts` + `w_rid`），`/x/player/wbi/v2` 现在不强制但加上无害。

# bilidown-native 接口契约（实现前必读）

## 编译
- 编译器：`E:\bilidown-re\toolchain\llvm\llvm-mingw-20261117-ucrt-x86_64\bin\clang++.exe`（clang 23.1.6，UCRT，C++23）
- 构建：`E:\bilidown-native\build\build.bat`（递归扫 src\**\*.cpp，静态链接单 exe）
- 语言标准 C++23，但**不要用 `std::ranges` 算法**（本工具链 libc++ 该头不完整，`std::ranges::sort` 编译失败）。`<format>`、`<expected>`、`<span>`、`<string_view>` 可用。
- 字符集：源码 UTF-8（`-fexec-charset=UTF-8 -finput-charset=UTF-8`），Windows API 用宽字符（`-municode`），入口 `wWinMain`。
- 一律 `#include "core/base.h"` 起手；include 路径根 = `E:\bilidown-native\src`。
- 禁用异常抛出（`-fno-exceptions` 未开，但不要 throw 跨模块）；错误用返回值 + 错误串。

## 命名空间
全部在 `namespace bd { }` 内。UI 子命名空间 `bd::theme`。

## 线程模型
- UI 线程只有一条：Win32 消息循环 + D2D 渲染。
- 工作线程：解析（网络）、下载、ffmpeg 混流。
- 跨线程回 UI 用 `Shell::get().postUi([]{ ... })`。

## 依赖方向（禁止反向 include）
```
core/  (base, str, md5, log, json, http, settings)   ← 不依赖任何上层
bili/  (wbi, api)      ← 依赖 core
dl/    (downloader, ffmpeg) ← 依赖 core, bili/model.h
ui/    (theme, d2d, widgets, pages, shell) ← 依赖 core, bili/model.h, dl/downloader.h
app/   (main.cpp)      ← 依赖 ui/shell.h
```

## 必须实现的源文件与归属（写作用域，互不重叠）
| 文件 | 归属 |
|---|---|
| `src/core/str.cpp` `src/core/md5.cpp` `src/core/log.cpp` `src/core/json.cpp` | 智能体 A |
| `src/core/http.cpp` `src/core/http_dl.cpp` | 智能体 B |
| `src/bili/wbi.cpp` `src/bili/api.cpp` | 智能体 C |
| `src/dl/downloader.cpp` `src/dl/ffmpeg.cpp` | 智能体 D |
| `src/ui/theme.cpp` `src/ui/d2d.cpp` `src/ui/widgets.cpp` | 智能体 E |
| `src/ui/pages.cpp` `src/ui/shell.cpp` `src/app/main.cpp` | 智能体 F（集成） |

**绝对不要修改任何 `.h` 头文件**——头就是契约。若发现契约不足，在自己 `.cpp` 里用 `static` 内部辅助函数解决，并在交付说明里写清缺什么。

## 关键常量（来自逆向原版）
- 主题色 `#33a06f`；左菜单宽 50px、背景 `#eaeaea`、图标 `#626266`、激活色 `#33a06f`+激活底 `#d2d2d2`（34×34 圆角 6.5px）；标题栏高 28px。
- 搜索框：宽 54%、高 44px、居中、上边距 140px、圆角 8px、边框 `#b9b9b9`、聚焦边框 `rgba(51,160,111,.6)`。
- 默认画质 `qn=16`（360P），audio `64`；登录后 80 / 192。
- B站 API base：`https://api.bilibili.com`，Referer `https://www.bilibili.com`，UA 用 Chrome 桌面 UA。
- `fnval=4048` 取 DASH；`fourk=1`；`fnver=0`。
- 空间/搜索类接口要走 wbi 签名（`wts` + `w_rid`），`/x/player/wbi/v2` 现在不强制但加上无害。
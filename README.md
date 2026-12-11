# bilidown-ce

<p align="center">
  <a href="https://github.com/LAIXINQUAN/bilidown-ce/releases"><img alt="version" src="https://img.shields.io/badge/dynamic/json?url=https%3A%2F%2Flaixinquan.github.io%2Fbilidown-ce%2Fversion.json&query=%24.version&label=version&color=33a06f"></a>
  <a href="LICENSE"><img alt="license" src="https://img.shields.io/github/license/LAIXINQUAN/bilidown-ce"></a>
  <img alt="platform" src="https://img.shields.io/badge/platform-Windows%2010%20%2F%2011-0078d4">
  <img alt="C++" src="https://img.shields.io/badge/C%2B%2B-23-00599c">
  <a href="https://github.com/LAIXINQUAN/bilidown-ce/commits/main"><img alt="last commit" src="https://img.shields.io/github/last-commit/LAIXINQUAN/bilidown-ce"></a>
  <a href="https://github.com/LAIXINQUAN/bilidown-ce"><img alt="repo size" src="https://img.shields.io/github/repo-size/LAIXINQUAN/bilidown-ce"></a>
  <a href="https://github.com/iuroc/bilidown"><img alt="upstream" src="https://img.shields.io/badge/upstream-iuroc%2Fbilidown-6c757d"></a>
</p>

B 站视频下载器，C++23 写，界面用 Direct2D 手工画。没有 Electron，不需要 .NET 运行时，编译产物是一个静态链接的 exe。

滚动条、勾选框、下拉框、气泡提示、弹幕字幕样式都是自己画的。第三方框架在这份代码里只出现在网络和 JSON 那几层。

---

## 下载

[下载页](https://laixinquan.github.io/bilidown-ce/download/) 可以选版本和来源。不想开网页的话：

| 版本 | GitHub | 蓝奏云 |
|---|---|---|
| 安装版 | [bilidown-1.0.4-Setup.exe](https://github.com/LAIXINQUAN/bilidown-ce/releases/download/v1.0.4/bilidown-1.0.4-Setup.exe) | [i5Gi24jd40md](https://laiqb.lanzoum.com/i5Gi24jd40md)（密码 `7tj3`） |
| 便携版 | [bilidown-1.0.4-portable-x64.zip](https://github.com/LAIXINQUAN/bilidown-ce/releases/download/v1.0.4/bilidown-1.0.4-portable-x64.zip) | [ivsMP4jd40ja](https://laiqb.lanzoum.com/ivsMP4jd40ja)（密码 `fs9o`） |
| ffmpeg 精简包（可选） | [ffmpeg-min-1.0.2.zip](https://laixinquan.github.io/bilidown-ce/ffmpeg-min-1.0.2.zip) | [iaDEV4jd42wf](https://laiqb.lanzoum.com/iaDEV4jd42wf)（密码 `61v1`） |

ffmpeg 单独说明和完整版入口在 <https://laixinquan.github.io/bilidown-ce/download/ffmpeg/>。

安装版落到 `%LOCALAPPDATA%\Programs\bilidown-ce`，卸载走「应用和功能」。便携版解压即用，认 exe 旁边的 `portable.txt`，配置和登录态写在同目录 `data\`，不碰 `%APPDATA%`。两个包都带了 ffmpeg，所以体积三四 MB，解压后十 MB 左右（其中 2.7 MB 是 ffmpeg.exe）。这个 ffmpeg 是按混流和转 mp3 裁过的精简版，只支持本地文件、mp4/mp3、aac 解码，够下载用；要别的功能就自己换完整版，在设置页填路径即可。

---

## 功能

粘贴 BV 号、av 号、`b23.tv` 短链，或者带分P参数的完整链接都能解析。窗口切回来时会读一眼剪贴板，有链接就自动填。合集和多分P会展开成选集，勾哪几集就下哪几集。

下载走 DASH，音轨视频轨分开拉，下完交给 ffmpeg 混成 mp4。只想听的话可以只取音轨转 mp3。画质 8K 到 360P 共 11 档，音质 192K / 132K / 64K。分片是多线程的，支持断点续传、暂停继续、失败重试；并发任务数和单任务连接数都能调。目标目录里已有同名文件时会自己加后缀（`标题_2.mp4`），不会把上一个盖掉。

封面、弹幕、字幕、nfo 这些可以下完再补，不用重下一遍：

- 封面取原图画质
- 弹幕出 `xml` 原始文件，或者转 `ass` 直接挂播放器（1920x1080 底部居中）
- CC 字幕转 `srt` / `ass` / `xml`，多语言可以同时出
- nfo 是给 Emby、Jellyfin 刮削用的元数据
- 音乐单独导 mp3

还有扫码登录（登了才有 1080P 及以上）、深色主题、任务列表持久化。崩溃时会写 minidump 和带符号的调用栈，`tools/sym.ps1` 能把偏移还原到源码行。

---

## 构建

### 依赖

| 项 | 版本 / 说明 |
|---|---|
| 编译器 | clang++ ≥ 17，UCRT 目标（llvm-mingw 或 LLVM 官方 Windows 包） |
| 标准 | C++23 |
| 系统 | Windows 10 1809+ / Windows 11 |
| 运行期 | 无。所有库静态链接（系统 DLL 除外） |

> 工具链是 clang 23 + llvm-mingw 的 libc++，C++20/23 大体齐了，只有 ranges 家族缺得比较散：`views::filter` / `transform` / `join` / `keys` / `values`、`ranges::sort` / `find_if` / `minmax` 都能用，而 `views::chunk` 这类 C++23 新增的 adaptor 还没实现。代码里碰到没有的一律绕开，不自己补实现。
>
> `<format>` / `<expected>` / `<span>` / `<string_view>` 都可用，实测过。

### 编译

```bat
build.bat
```

产物在 `build\out\bilidown.exe`。脚本会递归扫 `src\**\*.cpp` 生成响应文件再一次性喂给 clang，加源文件不用动脚本。编译器路径在 `build.bat` 顶部的 `LLVM` 变量里，改成你自己的。

### 运行期可选组件

ffmpeg 用于混流和转 mp3。程序按这个顺序找：exe 同目录 `bin\ffmpeg.exe` → exe 同目录 `ffmpeg.exe` → exe 同目录 `resources\bin\ffmpeg.exe` → 系统 `PATH` → `%LOCALAPPDATA%\Programs\bilidown\resources\bin\ffmpeg.exe`。

一个都找不到也照样能跑，只下载不混流时不受影响；真要混流了会明确报 "ffmpeg not found"，不会静默失败。

不想装完整 ffmpeg 的话，上面下载表里的「ffmpeg 精简包」只有一个 `ffmpeg.exe`（1.2 MB 压缩，解压 2.7 MB），丢进 exe 同目录的 `bin\` 即可。它是按混流需求裁过的构建，只保留了 mov 解复用、mp4/mp3 复用、aac 解码、mp3 编码和重采样，足够混流和转 mp3。设置页「附加项」里也有个「下载 ffmpeg」按钮，点了会在浏览器打开 <https://laixinquan.github.io/bilidown-ce/download/ffmpeg/>，精简包和完整版都在那个页面上选；下完解压出 `ffmpeg.exe`，用旁边的「导入 ffmpeg.exe」指一下就好，不用管路径规则。这个按钮读的是更新源下发的 `ffmpeg-url`，没下发时用上面那个页面的地址。

---

## 目录结构

```
src/
  core/     base str md5 log json http http_dl settings qr crash update version
  bili/     wbi(签名) api(接口) model(数据结构)
  dl/       downloader(调度/分片/续传) ffmpeg(子进程) extras(周边产物) tasks_store(持久化)
  ui/       theme d2d widgets pages shell + aboutdlg batchdlg euladlg covercache tray dlpage
  app/      main.cpp
docs/CONTRACT.md    模块契约与常量（改代码前先看这个）
tools/sym.ps1       把崩溃偏移还原成 文件:行
```

依赖方向单向，反向 include 一律视为错误：

```
core ← bili ← dl ← ui ← app
```

线程就两条。UI 单线程跑 Win32 消息循环和 D2D 渲染，网络、下载、ffmpeg 全在后台；后台要回 UI 一律走 `Shell::postUi`，别直接碰窗口句柄。

---

## 数据位置

| 内容 | 路径 |
|---|---|
| 配置 | `%APPDATA%\bilidown-native\settings.json` |
| 任务列表 | 同目录 `tasks.json` |
| 崩溃报告 | 同目录 `crashes\` |

cookie 以明文存在 settings.json 里。本机工具，这是权衡过的取舍，但共用机器上还是自己留意。

---

## 联网行为

只访问 `api.bilibili.com`（解析视频、取流地址）、`*.bilivideo.com` 和 `*.hdslb.com`（下分片、封面、字幕、弹幕）、`passport.bilibili.com`（扫码登录）。

不发统计，不发遥测，不上报崩溃。唯一例外是你在设置页手动点「检查更新」——点一次请求一次发布源，不点不发。

---

## 已知限制

- 只有 Windows。Direct2D + Win32 是硬依赖，跨平台等于重写整个 ui 层
- 未登录时 80 以上的档位锁着（1080P 起），非大会员再锁 112 以上
- 大会员专享画质按账号权益判定，程序本身不做绕过

---

## License

[MIT](LICENSE) © 2026 LAQB (LAIXINQUAN)

用之前读一遍 [用户协议与隐私说明](PRIVACY.md)——会连哪些地址、Cookie 存在哪、卸载留什么，都写在那。

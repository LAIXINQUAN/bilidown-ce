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

> 一个用 C++23 + Direct2D 手写界面的 B 站视频下载器。不打包 Electron、不依赖 .NET 运行时，编译产物是单个静态链接的 exe。

界面全部是自绘的：滚动条、勾选框、下拉框、气泡提示、弹幕字幕样式，没有一行业务 UI 来自第三方框架。

---

## 下载

打开 [下载页](https://laixinquan.github.io/bilidown-ce/download/) 选版本和来源，或者直接走下面两条：

| 版本 | GitHub | 蓝奏云 |
|---|---|---|
| 安装版 | [bilidown-1.0.1-Setup.exe](https://github.com/LAIXINQUAN/bilidown-ce/releases/download/v1.0.1/bilidown-1.0.1-Setup.exe) | [iHefA4ihbu0b](https://laiqb.lanzoum.com/iHefA4ihbu0b)（密码 `38wh`） |
| 便携版 | [bilidown-1.0.1-portable-x64.zip](https://github.com/LAIXINQUAN/bilidown-ce/releases/download/v1.0.1/bilidown-1.0.1-portable-x64.zip) | [itdep4ihdluj](https://laiqb.lanzoum.com/itdep4ihdluj)（密码 `22ym`） |

安装版装到 `%LOCALAPPDATA%\Programs\bilidown-ce`，卸载在「应用和功能」里。便携版解压即用，
exe 旁边有 `portable.txt`，配置和登录态写在同目录的 `data\` 里，不碰 `%APPDATA%`。两个包都自带 ffmpeg。

---

## 功能

**解析**
- 粘贴 BV / av / 短链 `b23.tv` / 带分P参数的完整链接均可
- 复制到剪贴板后切换到窗口即自动识别并解析
- 合集、多分P 一次展开成选集列表，可勾选任意几条

**下载**
- DASH 音视频分流下载后 ffmpeg 混流；也可只下音轨转 mp3
- 画质 8K → 360P 共 11 档，音质 192K / 132K / 64K
- 多线程分片、断点续传、暂停/继续、失败重试
- 并发数、单任务连接数可调
- 同名文件自动避让（`标题_2.mp4`），不会把上一个覆盖掉

**附加产物**（下载完成后按需补）
| 项目 | 说明 |
|---|---|
| 封面 | 原图画质 |
| 弹幕 | `xml`（原始）或 `ass`（可直接挂播放器，1920x1080 底部居中） |
| 字幕 | CC 字幕转 `srt` / `ass` / `xml`，可多语言同时输出 |
| nfo | 刮削用元数据，配合 Emby / Jellyfin |
| 音乐 | 单独导出 mp3 |

**其他**
- 扫码登录（登录后解锁 1080P 及以上）
- 深色主题
- 任务列表持久化，关掉再开还在
- 崩溃时自动写 minidump + 带符号的调用栈（`tools/sym.ps1` 可还原到源码行）

---

## 构建

### 依赖

| 项 | 版本 / 说明 |
|---|---|
| 编译器 | clang++ ≥ 17，UCRT 目标（llvm-mingw 或 LLVM 官方 Windows 包） |
| 标准 | C++23 |
| 系统 | Windows 10 1809+ / Windows 11 |
| 运行期 | 无。所有库静态链接（系统 DLL 除外） |

> `std::ranges` 算法在本工具链的 libc++ 里不完整，代码中刻意避开；`<format>` / `<expected>` / `<span>` / `<string_view>` 可用。

### 编译

```bat
build.bat
```

产物 `build\out\bilidown.exe`。脚本会递归扫 `src\**\*.cpp` 生成响应文件再一次性喂给 clang，所以新增源文件不用改脚本。

编译器路径在 `build.bat` 顶部的 `LLVM` 变量里，改成你自己的即可。

### 运行期可选组件

**ffmpeg** —— 混流、转 mp3 需要。程序按以下顺序找：

1. exe 同目录 `bin\ffmpeg.exe`
2. exe 同目录 `ffmpeg.exe`
3. exe 同目录 `resources\bin\ffmpeg.exe`
4. 系统 `PATH`
5. `%LOCALAPPDATA%\Programs\bilidown\resources\bin\ffmpeg.exe`

找不到也能用：只下载不混流时不受影响，涉及混流会明确报 "ffmpeg not found"。

---

## 目录结构

```
src/
  core/     base str md5 log json http http_dl settings qr crash update
  bili/     wbi(签名) api(接口) model(数据结构)
  dl/       downloader(调度/分片/续传) ffmpeg(子进程) extras(周边产物) tasks_store(持久化)
  ui/       theme d2d widgets pages shell + aboutdlg batchdlg covercache tray dlpage
  app/      main.cpp
docs/CONTRACT.md    模块契约与常量（改代码前先看这个）
tools/sym.ps1       把崩溃偏移还原成 文件:行
```

依赖方向是单向的，禁止反向 include：

```
core ← bili ← dl ← ui ← app
```

线程模型固定两条：UI 单线程（Win32 消息循环 + D2D 渲染），后台做网络/下载/ffmpeg。跨线程回 UI 一律走 `Shell::postUi`。

---

## 数据位置

| 内容 | 路径 |
|---|---|
| 配置 | `%APPDATA%\bilidown-native\settings.json` |
| 任务列表 | 同目录 `tasks.json` |
| 崩溃报告 | 同目录 `crashes\` |

**cookie 以明文存在 settings.json 里**。这是本机工具的现实取舍，共享机器上请注意。

---

## 联网行为

程序只访问以下地址：

- `api.bilibili.com` —— 解析视频信息、取流地址
- `*.bilivideo.com` / `*.hdslb.com` —— 下载分片、封面、字幕、弹幕
- `passport.bilibili.com` —— 扫码登录

不发送任何统计、遥测、崩溃上报。唯一例外是你在设置页手动点「检查更新」时请求一次发布源，不点不发。

---

## 已知限制

- 仅 Windows。Direct2D + Win32 是硬依赖，跨平台需要重写整个 ui 层
- 需要登录才能拿到高画质；未登录时高码率档位会提示「请登录后使用」
- 大会员专享画质按账号权益判定，程序本身不做绕过

---

## License

[MIT](LICENSE) © 2026 LAQB (LAIXINQUAN)

使用前请读一遍 [用户协议与隐私说明](PRIVACY.md)：它写清楚了程序会连哪些地址、Cookie 存在哪、卸载时留什么。

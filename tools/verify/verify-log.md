# 回归记录

由 `tools/verify/run-all.bat` 自动追加，**不要手改**（下次运行会整份重渲染）。
机器可读的真源在 `verify-history.json`，本文件只是视图。

| 时间 | 提交 | 结果 | 耗时 | 说明 |
|---|---|---|---|---|
| 2026-12-08 18:53:42 | `ef2f6a7+dirty` | ✅ 7/7 | 27.0s | — |
| 2026-12-08 18:57:38 | `ef2f6a7+dirty` | ✅ 9/9 | 108.8s | — |
| 2026-12-08 19:03:12 | `ef2f6a7+dirty` | ✅ 8/8 | 26.0s | — |
| 2026-12-08 19:04:42 | `ef2f6a7+dirty` | ✅ 8/8 | 27.7s | — |
| 2026-12-08 19:08:47 | `ef2f6a7+dirty` | ✅ 9/9 | 84.4s | — |
| 2026-12-08 19:10:25 | `ef2f6a7+dirty` | ✅ 8/8 | 30.8s | — |
| 2026-12-08 20:02:19 | `ef2f6a7+dirty` | ✅ 9/9 | 85.2s | — |
| 2026-12-08 20:04:58 | `ef2f6a7+dirty` | ✅ 10/10 | 90.7s | — |
| 2026-12-08 20:07:16 | `ef2f6a7+dirty` | ✅ 10/10 | 89.1s | — |
| 2026-12-08 20:09:57 | `ef2f6a7+dirty` | ❌ 9/10 | 97.6s | 🔻 新退化：构建 · 失败：构建 |
| 2026-12-08 20:12:48 | `ef2f6a7+dirty` | ✅ 10/10 | 96.6s | 🔺 已修好：构建 |
| 2026-12-08 20:28:22 | `ef2f6a7+dirty` | ✅ 10/10 | 90.9s | — |
| 2026-12-09 13:52:00 | `b82cb06` | ✅ 10/10 | 111.1s | — |
| 2026-12-10 13:27:07 | `b82cb06+dirty` | ✅ 10/10 | 108.3s | — |
| 2026-12-10 13:40:01 | `b82cb06+dirty` | ✅ 10/10 | 89.4s | — |
| 2026-12-10 19:00:10 | `e76ec42+dirty` | ✅ 10/10 | 81.1s | — |
| 2026-12-10 23:46:15 | `731a1a8+dirty` | ✅ 10/10 | 83.2s | — |
| 2026-12-11 19:51:38 | `731a1a8+dirty` | ✅ 14/14 | 129.7s | — |
| 2026-12-11 20:25:23 | `731a1a8+dirty` | ✅ 14/14 | 124.3s | — |
| 2026-12-11 20:48:15 | `731a1a8+dirty` | ✅ 14/14 | 107.1s | — |
| 2026-12-11 21:59:40 | `51a5650+dirty` | ✅ 14/14 | 140.4s | — |
| 2026-12-11 22:16:27 | `51a5650+dirty` | ✅ 15/15 | 140.6s | — |
| 2026-12-11 23:06:07 | `b0ab3eb` | ✅ 15/15 | 154.0s | — |
| 2026-12-12 00:46:28 | `b54c8b9+dirty` | ❌ 16/17 | 114.5s | 失败：更新源解析 |
| 2026-12-12 00:48:15 | `b54c8b9+dirty` | ✅ 16/16 | 60.4s | 🔺 已修好：更新源解析 |
| 2026-12-22 21:50:01 | `561ebad+dirty` | ✅ 17/17 | 144.9s | — |
| 2026-12-22 21:57:06 | `561ebad+dirty` | ✅ 17/17 | 125.4s | — |
| 2026-12-22 22:37:35 | `561ebad+dirty` | ✅ 16/16 | 71.0s | — |

## 失败详情

### 2026-12-08 20:09:57 · `ef2f6a7+dirty`

**构建**（exit 1，原始日志 `build\out\verify\20261208-200819\00-构建.log`）

```
2 warnings generated.
E:/bilidown-native/src/ui/shell.cpp:23:9: warning: unknown pragma ignored [-Wunknown-pragmas]
   23 | #pragma comment(lib, "dwmapi.lib")
      |         ^
In file included from E:/bilidown-native/src/ui/shell.cpp:1:
E:\bilidown-native\src/ui/shell.h:97:11: warning: private field 'scrollSearch_' is not used [-Wunused-private-field]
   97 |     float scrollSearch_ = 0, scrollDownload_ = 0, scrollSetting_ = 0;
      |           ^
E:\bilidown-native\src/ui/shell.h:97:30: warning: private field 'scrollDownload_' is not used [-Wunused-private-field]
   97 |     float scrollSearch_ = 0, scrollDownload_ = 0, scrollSetting_ = 0;
      |                              ^
E:\bilidown-native\src/ui/shell.h:97:51: warning: private field 'scrollSetting_' is not used [-Wunused-private-field]
   97 |     float scrollSearch_ = 0, scrollDownload_ = 0, scrollSetting_ = 0;
      |                                                   ^
E:\bilidown-native\src/ui/shell.h:123:11: warning: private field 'dragging_' is not used [-Wunused-private-field]
  123 |     bool  dragging_ = false;
      |           ^
E:\bilidown-native\src/ui/shell.h:124:11: warning: private field 'dragStart_' is not used [-Wunused-private-field]
  124 |     POINT dragStart_{};
      |           ^
E:\bilidown-native\src/ui/shell.h:128:18: warning: private field 'lastClipCheck_' is not used [-Wunused-private-field]
  128 |     double       lastClipCheck_ = 0.0;
      |                  ^
7 warnings generated.
[BUILD FAILED]
```

### 2026-12-12 00:46:28 · `b54c8b9+dirty`

**更新源解析**（exit 3，原始日志 `build\out\verify\20261212-004433\07-更新源解析.log`）

```
current      = 1.0.5
feed         = (default: feishu -> version.json)
ok           = 1
source       = feishu
serverVersion= 1.0.5
newer        = 0
url          = https://laixinquan.github.io/bilidown-ce/
ffmpegUrl    = https://laixinquan.github.io/bilidown-ce/download/ffmpeg
notes        = 要控制在一百五十来个汉字以内——程序把它压成一行时上限 160 字节，超了会被截断成半句话（回归里有一条专门查这…
notes bytes  = 161
[FAIL] notes 被截断了（161 字节，上限 160），页面上那段话要写短些
```

